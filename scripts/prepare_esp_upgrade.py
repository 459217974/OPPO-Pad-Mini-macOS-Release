#!/usr/bin/env python3
"""Host-side dual-slot ESP upgrade staging helper for OPPO Pad Mini (OPD2515).

Strictly read-only with respect to any physical device: NEVER runs adb, fastboot,
or dd, and NEVER touches block devices or GPT.

What it does:
  1. Extracts the 5 kernel payload files (`kernel.macho`, `.adt`, `.vroot`,
     `.trustcache`, `.gpuaddon`) from an uncompressed `opd2515-macos-27.3-boot.img`
     (Android Boot Image Header v0), renaming them to `kernel-<slot>.macho*`.
  2. Extracts the exact `args = "..."` kernel command line embedded in the new
     boot image's `unixnu.toml` and writes `kernel-args.txt`. Refuses first-install
     Data reset arguments before staging any output.
  3. Generates `Payloads/SHA256SUMS.txt` so you can verify integrity on the tablet
     immediately after copying to `/EFI/UniXNU/Payloads/`.
  4. If `--existing-toml` is provided, writes an updated `unixnu.toml` that modifies
     ONLY the targeted slot entry (`macos-next` by default; `macos-stable` requires
     `--promote-stable`), leaving the other slot and all other entries untouched,
     and prints a token-level diff of kernel boot-args. The new image's arguments
     replace the release's; arguments added by hand to the entry that starts now
     (`[boot] default`, else the targeted one) are kept after them, see
     `merge_boot_args()`.

Examples:
  # Stage v0.3.2 into the `next` canary slot (leaves `stable` untouched):
  python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \\
      --slot next --existing-toml esp-backup/unixnu.toml.orig \\
      --set-ui-scale 4 --enable-boot-guard --out esp-stage/next

  # After verifying `next` boots cleanly, promote to `stable`:
  python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \\
      --slot stable --promote-stable --existing-toml esp-backup/unixnu.toml.next \\
      --out esp-stage/stable

  # The new kernel belongs to another macOS version, whose system disk replaces the current one (docs/UPGRADE_GUIDE.md):
  python3 scripts/prepare_esp_upgrade.py <boot image> --slot next --os-change first-boot --os-label "27.3.1 (build)" \\
      --existing-toml esp-backup/unixnu.toml.orig --out esp-stage/next
  # ... and once it has proved itself:
  python3 scripts/prepare_esp_upgrade.py <boot image> --slot stable --promote-stable --os-change finish \\
      --os-label "27.3.1 (build)" --existing-toml esp-backup/unixnu.toml.next --out esp-stage/stable
"""
from __future__ import annotations

import argparse
import hashlib
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PAYLOAD_FILES = (
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.vroot",
    "kernel.macho.trustcache",
    "kernel.macho.gpuaddon",
)


# Keys of boot arguments that earlier releases set and board/opd2515/board.toml no longer has: armcpu-diagnostics
# (v0.2.5) and ca-free-wakeup (up to v0.5.2). They count as the release's, so an upgrade removes them. vmm-hide, which
# v0.2.5 also set, is not one of them: an explicit vmm-hide=... is how a user replaces the built-in list
# (board/opd2515/package/KeyStoreProbe.cpp). Equal to OPDUnixnuToml.retiredBootArgKeys in
# tools/tablet/OPDUpdater/OPDUpdaterCore.swift (tests/test_prepare_esp_upgrade.py checks both).
RETIRED_BOOT_ARG_KEYS = frozenset({"armcpu-diagnostics", "ca-free-wakeup"})
# DarwinBoot keeps the command line in 1024 bytes with its terminating zero (AGENTS.md: below 1020 B).
MAX_BOOT_ARGS_BYTES = 1019


def boot_arg_key(token: str) -> str:
    """`key=value` and `-flag` tokens are told apart by what comes before `=`."""
    return token.split("=", 1)[0]


def merge_boot_args(current: str, release: str, managed_keys: frozenset[str] = frozenset()) -> str:
    """The release's boot arguments, followed by the ones the user added to `current`, in their order.

    A token of `current` is the user's when its key is neither in `release`, nor in `managed_keys`, nor in
    RETIRED_BOOT_ARG_KEYS. `data-reset` is never carried over.
    """
    ours = set(managed_keys) | RETIRED_BOOT_ARG_KEYS | {"data-reset"} | {boot_arg_key(t) for t in release.split()}
    user = [t for t in current.split() if boot_arg_key(t) not in ours]
    if not user:
        return release
    merged = " ".join([release, *user])
    if any(c in merged for c in ('\\', '"', '\0')):
        raise ValueError("Expected plain, unescaped XNU boot arguments in the existing unixnu.toml")
    size = len(merged.encode("utf-8"))
    if size > MAX_BOOT_ARGS_BYTES:
        raise ValueError(
            f"Boot arguments with the ones added by hand take {size} bytes, DarwinBoot takes fewer than "
            f"{MAX_BOOT_ARGS_BYTES + 1}. Remove some of your own from unixnu.toml."
        )
    return merged


def entry_args(toml_text: str, entry_id: str) -> str | None:
    """`args` of the `[[entry]]` with `id = "<entry_id>"`, None when there is none."""
    in_entry = matched = False
    for line in toml_text.splitlines():
        s = line.strip()
        if s == "[[entry]]":
            in_entry, matched = True, False
            continue
        if s.startswith("["):
            in_entry = matched = False
            continue
        if in_entry and re.match(rf'^id\s*=\s*"{re.escape(entry_id)}"\s*$', s):
            matched = True
        elif in_entry and matched:
            m = re.match(r'^args\s*=\s*"(.*)"\s*$', s)
            if m:
                return m.group(1)
    return None


def default_entry(toml_text: str) -> str | None:
    in_boot = False
    for line in toml_text.splitlines():
        s = line.strip()
        if s.startswith("["):
            in_boot = re.fullmatch(r"\[boot\](?:\s*#.*)?", s) is not None
            continue
        m = re.match(r'^default\s*=\s*"(.*)"', s) if in_boot else None
        if m:
            return m.group(1)
    return None


def start_entry(toml_text: str) -> str | None:
    """The entry that boots when nobody chooses one: `[boot] default`, or, when that is the startup-disk picker
    (`Picker/UniXNUPicker.efi`), the picker's `default=` argument, else the first xnu entry that is not the fallback
    (as UniXNU's PickerOptions() and OPDParsedUnixnuToml.startEntry). None for an efi or action default."""
    import tomllib
    config = tomllib.loads(toml_text)
    boot = config.get("boot", {})
    entries = [e for e in config.get("entry", []) if isinstance(e, dict)]
    by_id = {e.get("id"): e for e in entries}
    start = boot.get("default")
    entry = by_id.get(start)
    if entry is not None and entry.get("type") == "efi" and \
            re.split(r"[/\\]", str(entry.get("path", "")))[-1].lower() == "unixnupicker.efi":
        start = next((t[len("default="):] for t in str(entry.get("args", "")).split() if t.startswith("default=")), None)
        if start is None:
            start = next((e.get("id") for e in entries if e.get("type") == "xnu" and e.get("id") != boot.get("fallback")),
                         boot.get("fallback"))
        entry = by_id.get(start)
    if entry is not None and entry.get("type", "xnu") != "xnu":
        return None
    return start


def slot_args(existing_text: str, entry_id: str, release: str) -> str:
    """The arguments for `entry_id`: the release's, with what the user added to the entry that starts now."""
    start = start_entry(existing_text)
    current = (entry_args(existing_text, start) if start else None)
    if current is None:
        current = entry_args(existing_text, entry_id) or ""
    return merge_boot_args(current, release)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def align_up(val: int, page: int) -> int:
    return ((val + page - 1) // page) * page


def extract_ramdisk_bytes(boot_img: Path) -> bytes:
    with boot_img.open("rb") as f:
        hdr = f.read(4096)
    if len(hdr) < 4096 or hdr[:8] != b"ANDROID!":
        raise ValueError(f"{boot_img} is not a valid Android boot image (missing ANDROID! magic)")
    kernel_size, _, ramdisk_size, _, _, _, _, page_size, hdr_ver = struct.unpack_from("<9I", hdr, 8)
    if hdr_ver != 0 or page_size not in (2048, 4096):
        raise ValueError(f"Unsupported Android boot header version={hdr_ver}, page_size={page_size}")
    r_off = page_size + align_up(kernel_size, page_size)
    total = boot_img.stat().st_size
    if r_off + ramdisk_size > total:
        raise ValueError(f"Boot image truncated: need {r_off + ramdisk_size} bytes, got {total}")
    with boot_img.open("rb") as f:
        f.seek(r_off)
        return f.read(ramdisk_size)


def extract_from_fat32(
    ramdisk_path: Path,
    dst_dir: Path,
    optional_files: dict[str, str] | None = None,
) -> str:
    """Copy PAYLOAD_FILES (and any existing optional_files) into dst_dir and return unixnu.toml text."""
    if shutil.which("mcopy") and shutil.which("mtype"):
        for name in PAYLOAD_FILES:
            subprocess.run(
                ["mcopy", "-o", "-i", str(ramdisk_path), f"::/EFI/UniXNU/Payloads/{name}", str(dst_dir / name)],
                check=True,
            )
        for fat_rel, dst_name in (optional_files or {}).items():
            subprocess.run(
                ["mcopy", "-o", "-i", str(ramdisk_path), f"::/{fat_rel.lstrip('/')}", str(dst_dir / dst_name)],
                capture_output=True,
                check=False,
            )
        toml_text = subprocess.check_output(
            ["mtype", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml"],
            text=True,
        )
        return toml_text

    if shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory(prefix="opd-fat32-mnt-") as mnt:
            raw = subprocess.check_output(
                [
                    "hdiutil",
                    "attach",
                    "-readonly",
                    "-nobrowse",
                    "-noverify",
                    "-mountpoint",
                    mnt,
                    "-imagekey",
                    "diskimage-class=CRawDiskImage",
                    "-plist",
                    str(ramdisk_path),
                ]
            )
            info = plistlib.loads(raw)
            dev_entry = None
            for ent in info.get("system-entities", []):
                dev = ent.get("dev-entry", "")
                if dev.startswith("/dev/disk"):
                    dev_entry = dev
                    break
            mount_point = Path(mnt)
            try:
                for name in PAYLOAD_FILES:
                    shutil.copy2(mount_point / "EFI" / "UniXNU" / "Payloads" / name, dst_dir / name)
                for fat_rel, dst_name in (optional_files or {}).items():
                    src = mount_point / fat_rel.lstrip("/")
                    if src.is_file():
                        shutil.copy2(src, dst_dir / dst_name)
                return (mount_point / "EFI" / "UniXNU" / "unixnu.toml").read_text(encoding="utf-8")
            finally:
                target = dev_entry or str(mount_point)
                r = subprocess.run(["hdiutil", "detach", "-quiet", target], check=False)
                if r.returncode != 0:
                    subprocess.run(["hdiutil", "detach", "-force", "-quiet", target], check=False)

    raise RuntimeError(
        "Neither `mtools` (mcopy/mtype) nor macOS `hdiutil` was found. "
        "Install mtools (`brew install mtools` or `apt install mtools`) and retry."
    )


def refuse_data_reset(args: str) -> None:
    """RamBlock discards persistent Data for 1 or 2. XNU also accepts bare keys and other integer spellings, so only an
    explicit 0 passes."""
    for token in args.split():
        if token.partition("=")[0] == "data-reset" and token != "data-reset=0":
            raise ValueError(f"Refusing {token} during upgrade: it can erase SHNGDATA. "
                             "Use boot arguments without data-reset.")


def parse_xnu_args(toml_text: str) -> str:
    """Read the embedded command line for ESP staging and OTA payload extraction."""
    in_entry = False
    is_xnu = False
    for line in toml_text.splitlines():
        s = line.strip()
        if s == "[[entry]]":
            in_entry = True
            is_xnu = False
            continue
        if s.startswith("["):
            in_entry = False
            continue
        if in_entry and re.match(r'^type\s*=\s*"xnu"\s*$', s):
            is_xnu = True
        elif in_entry and is_xnu:
            m = re.match(r'^args\s*=\s*"(.*)"\s*$', s)
            if m:
                args = m.group(1)
                # UniXNU payload.py emits plain tokens. Its TOML reader decodes
                # escapes before boot, so do not validate a different token stream.
                if any(c in args for c in ('\\', '"', '\0')):
                    raise ValueError("Expected plain, unescaped XNU boot arguments for upgrade")
                refuse_data_reset(args)
                return args
    raise ValueError("Could not find `args = \"...\"` for a `type = \"xnu\"` entry in unixnu.toml")


def patch_slot_toml(existing_text: str, entry_id: str, new_args: str) -> tuple[str, str | None]:
    """Replace only the `args = "..."` line inside `[[entry]]` with `id = "<entry_id>"`."""
    lines = existing_text.splitlines(keepends=True)
    in_entry = False
    matched_entry = False
    replaced = False
    old_args: str | None = None
    out: list[str] = []

    for line in lines:
        s = line.strip()
        if s == "[[entry]]":
            in_entry = True
            matched_entry = False
            out.append(line)
            continue
        if s.startswith("["):
            in_entry = False
            matched_entry = False
            out.append(line)
            continue
        if in_entry and re.match(rf'^id\s*=\s*"{re.escape(entry_id)}"\s*$', s):
            matched_entry = True
            out.append(line)
            continue
        if in_entry and matched_entry and not replaced:
            m = re.match(r'^(\s*args\s*=\s*)"(.*)"(\s*)$', line.rstrip("\r\n"))
            if m:
                old_args = m.group(2)
                eol = "\r\n" if line.endswith("\r\n") else "\n"
                out.append(f'{m.group(1)}"{new_args}"{m.group(3)}{eol}')
                replaced = True
                continue
        out.append(line)

    if not replaced:
        raise ValueError(
            f'Could not find `[[entry]]` with `id = "{entry_id}"` and an `args = "..."` line in the provided unixnu.toml'
        )
    return "".join(out), old_args


def ensure_ui_scale(toml_text: str, scale: int) -> tuple[str, bool]:
    """Ensure `[ui]` has `scale = <scale>` without disturbing other sections."""
    lines = toml_text.splitlines(keepends=True)
    out: list[str] = []
    in_ui = False
    found_ui = False
    replaced = False
    eol = "\r\n" if "\r\n" in toml_text else "\n"

    for line in lines:
        s = line.strip()
        if re.fullmatch(r"\[ui\](?:\s*#.*)?", s):
            in_ui = True
            found_ui = True
            out.append(line)
            continue
        if s.startswith("["):
            if in_ui and not replaced:
                out.append(f"scale = {scale}{eol}")
                replaced = True
            in_ui = False
            out.append(line)
            continue
        if in_ui and not replaced and re.match(r"^scale\s*=", s):
            comment = re.search(r"[ \t]*#.*$", line.rstrip("\r\n"))
            suffix = comment.group(0) if comment else ""
            out.append(f"scale = {scale}{suffix}{eol}")
            replaced = True
            continue
        out.append(line)

    if in_ui and not replaced:
        if out and not out[-1].endswith(("\n", "\r")):
            out.append(eol)
        out.append(f"scale = {scale}{eol}")
        replaced = True

    if not found_ui:
        # Insert `[ui]\nscale = <scale>` right before the first `[[driver]]` or `[[entry]]` or `[kits]`.
        block = f"[ui]{eol}scale = {scale}{eol}{eol}"
        inserted = False
        rebuilt: list[str] = []
        for line in out:
            s = line.strip()
            if not inserted and s in ("[kits]", "[[driver]]", "[[entry]]"):
                rebuilt.append(block)
                inserted = True
            rebuilt.append(line)
        if not inserted:
            if rebuilt and not rebuilt[-1].endswith(("\n", "\r")):
                rebuilt.append(eol)
            rebuilt.append(f"{eol}{block}")
        return "".join(rebuilt), True

    return "".join(out), "".join(out) != toml_text


def ensure_boot_guard(
    toml_text: str,
    fallback: str = "macos-stable",
    max_failures: int = 2,
    platform: str = "qcom-sm8845",
) -> tuple[str, bool]:
    """Ensure `[boot]` contains `fallback`, `max_failures`, and `boot_guard_platform`."""
    lines = toml_text.splitlines(keepends=True)
    out: list[str] = []
    in_boot = False
    found_boot = False
    seen_fb = False
    seen_mf = False
    seen_plat = False
    eol = "\r\n" if "\r\n" in toml_text else "\n"

    def flush_missing() -> None:
        nonlocal seen_fb, seen_mf, seen_plat
        missing_keys = not seen_fb or not seen_mf or (platform and not seen_plat)
        if missing_keys and out and not out[-1].endswith(("\n", "\r")):
            out.append(eol)
        if not seen_fb:
            out.append(f'fallback = "{fallback}"{eol}')
            seen_fb = True
        if not seen_mf:
            out.append(f"max_failures = {max_failures}{eol}")
            seen_mf = True
        if platform and not seen_plat:
            out.append(f'boot_guard_platform = "{platform}"{eol}')
            seen_plat = True

    for line in lines:
        s = line.strip()
        if re.fullmatch(r"\[boot\](?:\s*#.*)?", s):
            in_boot = True
            found_boot = True
            out.append(line)
            continue
        if s.startswith("["):
            if in_boot:
                flush_missing()
            in_boot = False
            out.append(line)
            continue
        if in_boot and re.match(r'^fallback\s*=', s):
            out.append(f'fallback = "{fallback}"{eol}')
            seen_fb = True
            continue
        if in_boot and re.match(r'^max_failures\s*=', s):
            out.append(f"max_failures = {max_failures}{eol}")
            seen_mf = True
            continue
        if in_boot and platform and re.match(r'^boot_guard_platform\s*=', s):
            out.append(f'boot_guard_platform = "{platform}"{eol}')
            seen_plat = True
            continue
        out.append(line)

    if in_boot:
        flush_missing()

    if not found_boot:
        plat_line = f'boot_guard_platform = "{platform}"{eol}' if platform else ""
        block = f'[boot]{eol}fallback = "{fallback}"{eol}max_failures = {max_failures}{eol}{plat_line}{eol}'
        # A table starts a new scope. Keep top-level keys (e.g. version) above it.
        insert_at = next((i for i, line in enumerate(out) if line.lstrip().startswith("[")), len(out))
        if insert_at > 0 and not out[insert_at - 1].endswith(("\n", "\r")):
            block = eol + block
        out.insert(insert_at, block)

    res = "".join(out)
    return res, res != toml_text


# DarwinBoot refuses a command line of 1023 bytes or more (docs/LESSONS_LEARNED.md L-18).
MAX_ARGS = 1000
FIRST_BOOT_ARG = "boot-guard-timeout=600"


def arg_key(token: str) -> str:
    return token.split("=", 1)[0]


def merge_args(existing: str, image: str, drop: list[str], from_image: list[str], extra: str | None) -> tuple[str, list[str]]:
    """The tablet's arguments in their order, then those only the image has. Returns them and a line per difference."""
    old, new = existing.split(), image.split()
    known = {arg_key(t) for t in old + new}
    for key in [*drop, *from_image]:
        if key not in known:
            raise ValueError(f"no boot argument is named {key!r}")
    new_by_key = {arg_key(t): t for t in new}
    out: list[str] = []
    notes: list[str] = []
    for token in old:
        key = arg_key(token)
        if key in drop:
            notes.append(f"dropped:           {token}")
        elif extra and key == arg_key(extra):
            if token != extra:
                notes.append(f"replaced:          {token}")
        elif key in new_by_key and new_by_key[key] != token:
            use_image = key in from_image
            notes.append(f"{'from the image:    ' if use_image else 'kept:              '}{new_by_key[key] if use_image else token}"
                         f" (the {'tablet' if use_image else 'image'} has {token if use_image else new_by_key[key]})")
            out.append(new_by_key[key] if use_image else token)
        else:
            if key not in new_by_key:
                notes.append(f"kept:              {token} (not in the image)")
            out.append(token)
    have = {arg_key(t) for t in old}
    for token in new:
        if arg_key(token) not in have and arg_key(token) not in drop and not (extra and arg_key(token) == arg_key(extra)):
            notes.append(f"added:             {token} (only in the image)")
            out.append(token)
    if extra:
        notes.append(f"added:             {extra}")
        out.append(extra)
    return " ".join(out), notes


def check_args(args: str) -> None:
    refuse_data_reset(args)
    if len(args.encode("utf-8")) > MAX_ARGS:
        raise ValueError(f"the boot arguments are {len(args.encode('utf-8'))} bytes long, more than {MAX_ARGS}; "
                         "leave some out with --drop-arg KEY")
    if not re.fullmatch(r'[ !#-\[\]-~]*', args):
        raise ValueError("the boot arguments contain a quote, a backslash or a character outside ASCII")


def addon_files(path: Path) -> list[str]:
    """Names of the files in a GPU addon (NGPUADD2, UniXNU scripts/make-gpu-addon.py)."""
    data = path.read_bytes()
    try:
        if data[:8] != b"NGPUADD2":
            raise ValueError
        at, names = 24, []
        for _ in range(struct.unpack_from("<I", data, 8)[0]):
            length, _mode, _size, packed = struct.unpack_from("<IIQQ", data, at)
            names.append(data[at + 24:at + 24 + length - 1].decode())
            at += 24 + align_up(length, 8) + align_up(packed, 8)
        if at > len(data):
            raise ValueError
    except (ValueError, struct.error):
        raise ValueError(f"{path.name} is not a GPU addon") from None
    return names


def check_gpu_plugin(args: str, addon: Path) -> None:
    """agx-nmone=0 with agx-nmv2=<names> sends programs to NMAdrenoMetal (Opd2515AgxAccelerator.cpp agx_nm_by_list), and
    without that bundle they have no Metal device; for WindowServer that means no desktop."""
    values = [token.partition("=")[::2] for token in args.split()]
    by_list = any(key == "agx-nmone" and re.fullmatch(r"0[xX]?0*", value) for key, value in values)
    if by_list and any(key == "agx-nmv2" and value for key, value in values) \
            and not any(name.startswith("GPUBundles/NMAdrenoMetal.bundle/") for name in addon_files(addon)):
        raise ValueError("agx-nmone=0 and agx-nmv2 select the NativeMetal GPU driver, which this image does not contain: the "
                         "desktop would not start. Use an image with NMAdrenoMetal.bundle, or go back to the image's driver "
                         "with --drop-arg agx-nmone --drop-arg agx-nmv2")


def set_toml_string(text: str, table: str, key: str, value: str, entry_id: str | None = None) -> str:
    """Sets `key = "value"` in `[table]`, or in the `[[entry]]` whose id is entry_id. The key must be there already."""
    lines = text.splitlines(keepends=True)
    header = "[[entry]]" if entry_id else f"[{table}]"
    starts = [i for i, line in enumerate(lines) if line.strip().startswith("[")] + [len(lines)]
    for first, end in zip(starts, starts[1:]):
        if lines[first].split("#")[0].strip() != header:
            continue
        body = range(first + 1, end)
        if entry_id and not any(re.match(rf'^\s*id\s*=\s*"{re.escape(entry_id)}"', lines[i]) for i in body):
            continue
        for i in body:
            m = re.match(rf'^(\s*{re.escape(key)}\s*=\s*)"[^"]*"(.*)$', lines[i], re.S)
            if m:
                lines[i] = f'{m.group(1)}"{value}"{m.group(2)}'
                return "".join(lines)
    raise ValueError(f"unixnu.toml has no `{key} = \"...\"` in {entry_id or header}")


def change_os(existing_text: str, image_args: str, args: argparse.Namespace, addon: Path) -> tuple[str, list[str]]:
    """unixnu.toml for a kernel of another macOS version, and what changed. Only one system disk fits on the tablet, so the
    other slot's kernel does not start with it: the first start selects Next, `finish` puts the same kernel in both."""
    import tomllib
    config = tomllib.loads(existing_text)
    entries = {e.get("id"): e for e in config.get("entry", [])}
    boot = config.get("boot", {})
    for slot in ("macos-stable", "macos-next"):
        if "args" not in entries.get(slot, {}):
            raise ValueError(f"unixnu.toml has no entry {slot} with args")
    if not re.fullmatch(r"[A-Za-z0-9 .()_-]{1,40}", args.os_label or ""):
        raise ValueError("--os-change needs --os-label, such as \"27.3.1 (build)\"")
    first = args.os_change == "first-boot"
    source = boot.get("default") if first else "macos-next"
    if source not in ("macos-stable", "macos-next"):
        raise ValueError(f"the default entry is {source!r}, neither macos-stable nor macos-next")
    drop = list(args.drop_arg) + ([] if first else [k for k in [arg_key(FIRST_BOOT_ARG)] if k not in args.drop_arg
                                                    and k in map(arg_key, entries[source]["args"].split())])
    merged, notes = merge_args(entries[source]["args"], image_args, drop, args.image_arg, FIRST_BOOT_ARG if first else None)
    compared = [f"boot arguments of {source}, compared with the image's:", *(f"  {note}" for note in notes or ["(identical)"])]
    try:
        check_gpu_plugin(merged, addon)
        check_args(merged)
    except ValueError as exc:
        raise ValueError("\n".join([str(exc), *compared])) from None
    default = "macos-next" if first else "macos-stable"
    changes = {("boot", "default"): default}
    if "fallback" in boot:
        # Boot Guard neither changes the entry nor limits the start of the fallback itself.
        changes["boot", "fallback"] = default
    for slot, name in (("macos-next", "Next"),) if first else (("macos-next", "Next"), ("macos-stable", "Stable")):
        changes[slot, "args"] = merged
        changes[slot, "title"] = f"OPPO Pad Mini (OPD2515) - macOS {args.os_label} ({name})"
    text = existing_text
    for (where, key), value in changes.items():
        text = set_toml_string(text, where, key, value, None if where == "boot" else where)
    want = tomllib.loads(existing_text)
    for (where, key), value in changes.items():
        (want["boot"] if where == "boot" else next(e for e in want["entry"] if e.get("id") == where))[key] = value
    if tomllib.loads(text) != want:
        raise ValueError("unixnu.toml could not be changed without changing other settings")
    report = [f"default: {boot.get('default')} -> {default}", *compared, f"length: {len(merged)} of at most {MAX_ARGS}"]
    if "fallback" in boot:
        report.append(f"fallback: {boot['fallback']} -> {default}")
    if first:
        report.append("macos-stable does not start with the new system disk, and Boot Guard does not help until `finish`: "
                      "if Next does not start, go back to Android.")
    return text, report


def format_args_diff(old_args: str, new_args: str) -> str:
    old_toks = old_args.split()
    new_toks = new_args.split()
    removed = [t for t in old_toks if t not in new_toks]
    added = [t for t in new_toks if t not in old_toks]
    if not removed and not added:
        return "  (identical — no boot-arg changes)"
    parts = []
    if removed:
        parts.append("  removed: " + " ".join(removed))
    if added:
        parts.append("  added:   " + " ".join(added))
    return "\n".join(parts)


def _prepare_menu(args: argparse.Namespace, new_args: str, raw: Path) -> tuple[str | None, list[str]]:
    """Render and validate the menu from the extracted payload before publishing the slot."""
    if args.existing_toml is None:
        check_args(new_args)
        template = Path(__file__).resolve().parent.parent / "releases" / "efi" / "unixnu.toml.template"
        if not template.is_file():
            return None, []
        return template.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", new_args), []

    if not args.existing_toml.is_file():
        raise ValueError(f"--existing-toml not found: {args.existing_toml}")
    existing_text = args.existing_toml.read_bytes().decode("utf-8")
    entry_id = f"macos-{args.slot}"
    if args.os_change:
        text, report = change_os(existing_text, new_args, args, raw / "kernel.macho.gpuaddon")
    else:
        merged = slot_args(existing_text, entry_id, new_args)
        check_args(merged)
        text, old = patch_slot_toml(existing_text, entry_id, merged)
        report = [f'Updated ONLY `id = "{entry_id}"`']
        if old is not None:
            report.extend([f"Boot-args diff for `{entry_id}`:", format_args_diff(old, merged)])
            kept = merged[len(new_args):].split()
            if kept:
                report.append("Kept (added by hand): " + " ".join(kept))
    if args.set_ui_scale is not None:
        text, changed = ensure_ui_scale(text, args.set_ui_scale)
        report.append(f"Applied `[ui] scale = {args.set_ui_scale}` ({'updated' if changed else 'already set'})")
    elif "[ui]" not in text:
        report.append("Tip: your existing unixnu.toml has no `[ui]` section; pass `--set-ui-scale 4` so all menu entries fit on portrait 1680x2520.")
    if args.enable_boot_guard:
        text, changed = ensure_boot_guard(text)
        report.append(f'Applied `[boot]` Boot Guard (`fallback = "macos-stable"`, `max_failures = 2`, {"updated" if changed else "already set"})')
    return text, report


def _stage_files(stage: Path, raw_dir: Path, args: argparse.Namespace, new_args: str) -> tuple[int, str]:
    payloads_out = stage / "Payloads"
    payloads_out.mkdir()

    sum_lines = [f"# OPD2515 ESP slot `{args.slot}` payload SHA-256 (source: {args.boot_img.name})"]
    total_bytes = 0
    for name in PAYLOAD_FILES:
        suffix = name[len("kernel.macho"):]
        dst_name = f"kernel-{args.slot}.macho{suffix}"
        src = raw_dir / name
        dst = payloads_out / dst_name
        shutil.copy2(src, dst)
        sz = dst.stat().st_size
        digest = sha256_file(dst)
        total_bytes += sz
        sum_lines.append(f"{digest}  {dst_name}")
        print(f"  {dst_name:32s} {sz:11,d} B  sha256={digest[:16]}...")

    sums_path = payloads_out / f"SHA256SUMS-{args.slot}.txt"
    sums_path.write_text("\n".join(sum_lines) + "\n", encoding="utf-8")
    (stage / "kernel-args.txt").write_text(new_args + "\n", encoding="utf-8")
    return total_bytes, sums_path.name


def _publish_slot(out: Path, stage: Path) -> None:
    """Keep the menu out of view during replacement and restore the old set on an I/O error."""
    payloads = Path("Payloads")
    if (out / payloads).is_symlink():
        raise ValueError("Payloads must belong to the staging directory")
    (out / payloads).mkdir(exist_ok=True)
    files = [p.relative_to(stage) for p in sorted((stage / payloads).iterdir())]
    files.append(Path("kernel-args.txt"))
    menus = [Path("unixnu.toml")]
    if (stage / "unixnu.toml.template-filled").exists():
        menus.append(Path("unixnu.toml.template-filled"))
    previous = Path(tempfile.mkdtemp(prefix=".opd-previous-", dir=out))
    saved: list[Path] = []
    published: list[Path] = []
    try:
        for name in menus + files:
            dst = out / name
            if dst.is_symlink() or (dst.exists() and not dst.is_file()):
                raise ValueError(f"Expected a regular staging file: {dst}")
            if dst.is_file():
                dst.replace(previous / name.name)
                saved.append(name)
        for name in files + menus:
            if (stage / name).is_file():
                (stage / name).replace(out / name)
                published.append(name)
    except BaseException:
        # Keep the backup directory if the filesystem also refuses a rollback.
        for name in reversed(published):
            (out / name).replace(stage / name)
        for name in reversed(saved):
            (previous / name.name).replace(out / name)
        previous.rmdir()
        raise
    for name in saved:
        (previous / name.name).unlink()
    previous.rmdir()


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Stage dual-slot kernel payloads and patched unixnu.toml for OPD2515 ESP upgrade (host-side only)."
    )
    ap.add_argument("boot_img", type=Path, help="Path to uncompressed opd2515-macos-27.3-boot.img")
    ap.add_argument(
        "--slot",
        choices=("next", "stable"),
        default="next",
        help="Target slot prefix (default: next; stable requires --promote-stable)",
    )
    ap.add_argument(
        "--promote-stable",
        action="store_true",
        help="Explicitly allow staging files for the `stable` fallback slot",
    )
    ap.add_argument(
        "--existing-toml",
        type=Path,
        default=None,
        help="Path to current unixnu.toml pulled from p17 unixnu_esp; writes patched copy to <out>/unixnu.toml",
    )
    ap.add_argument(
        "--set-ui-scale",
        type=int,
        default=None,
        help="Optional: ensure `[ui] scale = N` (e.g. 4 for OPD2515 portrait) in patched --existing-toml",
    )
    ap.add_argument(
        "--enable-boot-guard",
        action="store_true",
        help="Optional: ensure `[boot]` has `fallback = \"macos-stable\"` and `max_failures = 2` in patched --existing-toml",
    )
    ap.add_argument(
        "--os-change",
        choices=("first-boot", "finish"),
        help="The image belongs to another macOS version. first-boot (--slot next): select Next by default and give its first start "
             f"600 s ({FIRST_BOOT_ARG}). finish (--slot stable): the same kernel in both slots, Stable by default, normal time limit. "
             "Both keep the tablet's boot arguments and list the differences",
    )
    ap.add_argument("--os-label", help='With --os-change: the version shown in the boot menu, such as "27.3.1 (build)"')
    ap.add_argument("--drop-arg", action="append", default=[], metavar="KEY", help="With --os-change: leave this boot argument out")
    ap.add_argument("--image-arg", action="append", default=[], metavar="KEY",
                    help="With --os-change: use the image's value of this boot argument instead of the tablet's")
    ap.add_argument("--out", type=Path, required=True, help="Local host output directory (never a block device)")
    args = ap.parse_args()

    if args.slot == "stable" and not args.promote_stable:
        print("ERROR: refusing to stage `stable` slot without --promote-stable.", file=sys.stderr)
        print("  Recommended: stage and verify `--slot next` first, then re-run with `--slot stable --promote-stable`.", file=sys.stderr)
        return 2

    if args.os_change:
        if args.existing_toml is None or args.slot != ("next" if args.os_change == "first-boot" else "stable"):
            print("ERROR: --os-change first-boot goes with --slot next, finish with --slot stable; both need --existing-toml.", file=sys.stderr)
            return 2
    elif args.drop_arg or args.image_arg or args.os_label:
        print("ERROR: --os-label, --drop-arg and --image-arg need --os-change.", file=sys.stderr)
        return 2

    if not args.boot_img.is_file():
        print(f"ERROR: boot image not found: {args.boot_img}", file=sys.stderr)
        print("  Tip: run `bash scripts/boot_macos.sh --decompress-only` first.", file=sys.stderr)
        return 1

    if args.existing_toml is not None and args.set_ui_scale is not None and not 1 <= args.set_ui_scale <= 12:
        print(f"ERROR: --set-ui-scale must be 1..12 (got {args.set_ui_scale})", file=sys.stderr)
        return 2
    if args.os_change:
        # A failed OS transition must not leave a first-boot menu ready to deploy.
        menu = args.out / "unixnu.toml"
        if args.existing_toml.resolve() == menu.resolve():
            print("ERROR: --os-change needs an input menu outside the output menu path.", file=sys.stderr)
            return 2
        menu.unlink(missing_ok=True)

    with tempfile.TemporaryDirectory(prefix="opd2515-esp-stage-") as td:
        td_path = Path(td)
        ramdisk_path = td_path / "payload-ramdisk.fat32.img"
        print(f"[1/3] Extracting FAT32 payload ramdisk from {args.boot_img}...")
        ramdisk_path.write_bytes(extract_ramdisk_bytes(args.boot_img))

        raw_dir = td_path / "raw"
        raw_dir.mkdir()
        print("[2/3] Reading kernel payload bundle and embedded unixnu.toml...")
        embedded_toml = extract_from_fat32(ramdisk_path, raw_dir)
        try:
            new_args = parse_xnu_args(embedded_toml)
        except ValueError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return 1

        try:
            menu_text, report = _prepare_menu(args, new_args, raw_dir)
        except (OSError, ValueError) as exc:
            print(f"ERROR: cannot prepare unixnu.toml: {exc}", file=sys.stderr)
            return 1

        try:
            args.out.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(prefix=".opd-stage-", dir=args.out) as tmp:
                stage = Path(tmp)
                total_bytes, sums_name = _stage_files(stage, raw_dir, args, new_args)
                name = "unixnu.toml" if args.existing_toml is not None else "unixnu.toml.template-filled"
                if menu_text is not None:
                    (stage / name).write_bytes(menu_text.encode("utf-8"))
                print("[3/3] Publishing slot and menu...")
                _publish_slot(args.out, stage)
        except (OSError, ValueError) as exc:
            print(f"ERROR: cannot stage slot: {exc}", file=sys.stderr)
            return 1
    print(f"  Total staged ({args.slot}): {total_bytes / 1048576.0:.2f} MiB -> {args.out / 'Payloads'}")
    print(f"  Checksums written to: {args.out / 'Payloads' / sums_name}")
    for line in report:
        print(f"  {line}")
    if menu_text is not None:
        print(f"  Written: {args.out / name}")
        if args.existing_toml is None:
            print("  For safe dual-slot upgrades, prefer passing `--existing-toml` pulled from your tablet's unixnu_esp.")

    print("DONE. Follow docs/UPGRADE_GUIDE.md to copy these staged files into /EFI/UniXNU/ safely.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
