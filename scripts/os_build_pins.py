#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""List everything in this repository that belongs to one macOS build, and check that repeated values agree.

  python3 scripts/os_build_pins.py            the work list for moving to another build, with line numbers
  python3 scripts/os_build_pins.py --check    exit 1 when a code use of the build is not in the list below, or when two
                                              copies of a pinned value differ

The build is the one board.toml's os_profile names. --check also covers the builds of its [os_overrides] tables. Lines that only mention it in a comment are evidence for an offset or
a layout; they are counted per file, because the statement has to be verified again for a new build.
"""
from __future__ import annotations

import argparse
import ast
import importlib.util
import json
import os
import re
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

NAME = "rename: the build only names a directory, a file or a download"
VALUE = "replace: hashes, UUIDs, sizes and URLs of the build's files"
ABI = "regenerate: addresses, vtables or struct layouts read from the build's kernelcache"
FIXUP = "relocate: scripts/relocate_text_fixups.py writes the new entries"
RULE = "decide: behaviour that is tied to this build on purpose"
TEST = "follow: test vectors of the values above"

# Files with a code use of the build, and what a new build needs there. {build} stands for its name.
FILES: dict[str, tuple[str, ...]] = {
    ".github/workflows/private-personal-build.yml": (NAME,),
    "board/opd2515/board.toml": (FIXUP, NAME),
    "board/opd2515/configs/unixnu.local.toml.example": (NAME,),
    "board/opd2515/configs/text-fixup-places.toml": (FIXUP,),
    "board/opd2515/package/Opd2515Backlight.cpp": (ABI,),
    "board/opd2515/package/Opd2515Ethernet.cpp": (ABI,),
    "board/opd2515/package/Opd2515UsbNet.cpp": (ABI,),
    "board/opd2515/package/Opd2515WifiScan.h": (ABI,),
    "board/opd2515/patches/xnu/0048-opd2515-osproductversion-cap-proc-filter.patch": (RULE,),
    "board/opd2515/scripts/build-opd2515-drivers.py": (RULE, VALUE, ABI),
    "board/opd2515/scripts/hid-device-{build}.json": (ABI,),
    "board/opd2515/scripts/hid-event-service-{build}.json": (ABI,),
    "board/opd2515/scripts/legacy-display-{build}.json": (ABI,),
    "board/opd2515/scripts/net-ether-{build}.json": (ABI,),
    "board/opd2515/scripts/software-aes-{build}.json": (ABI,),
    "board/opd2515/scripts/usb-xhci-{build}.json": (ABI,),
    "board/opd2515/os-profiles/macos-27.3.1-26C91/unixnu.patch": (NAME, VALUE, ABI),
    "scripts/build_and_audit.sh": (NAME,),
    "scripts/build_shngroot.py": (VALUE, NAME),
    "scripts/deploy_esp_kernel.sh": (NAME,),
    "scripts/kernel_text_room.py": (NAME,),
    "scripts/ota_local_build.py": (VALUE, NAME),
    "scripts/preflight_audit.py": (NAME,),
    "scripts/prepare_runtime_inputs.py": (VALUE, NAME),
    "scripts/setup_build.sh": (NAME,),
    "tests/ota_updater_swift_test.swift": (TEST,),
    "tests/root_policies_host_test.cpp": (TEST,),
    "tests/test_cs_bitmap_text_fixup.py": (TEST,),
    "tests/test_ota_local_build.py": (TEST,),
    "tests/test_root_volname.py": (TEST,),
    "tests/test_runtime_inputs_helper.py": (TEST,),
    "tests/test_unixnu_kernel_patches.py": (TEST,),
    "tests/updater_subprocess_swift_test.swift": (TEST,),
    "tests/wifi_host_test.cpp": (TEST,),
    "tools/tablet/OPDUpdater/OPDUpdaterCore.swift": (VALUE,),
    "tools/tablet/OPDUpdater/OPDUpdaterSystem.swift": (RULE,),
    "tools/tablet/aks-fv-check.sh": (RULE,),
    "tools/upgrade_26c91_unattended.sh": (NAME,),
}

# Files that belong to a build of [os_overrides] only.
EXTRA_FILES: dict[str, tuple[str, ...]] = {
    "board/opd2515/os-profiles/macos-27.3.1-26C91/xnuprelink.patch": (ABI,),
    "board/opd2515/package/Opd2515RootVolname.h": (RULE, VALUE),
    "tests/root_read_host_test.cpp": (TEST,),
    "tests/test_os_build_tools.py": (TEST,),
}

# Build-specific parts of the UniXNU checkout, which is a separate repository.
UNIXNU = (
    ("profiles/os/macos-<version>-<build>/profile.toml", "IPSW URL, kernelcache hash, AMFI entry address, volume UUIDs and image hashes"),
    ("profiles/os/macos-<version>-<build>/patches/xnu/series",
     "add patches/xnu-12377/darwin26-launch-constraint-kpi.patch when scripts/check_kext_symbols.py lists launch_constraint_data_* as new gaps"),
    ("kits/XnuPrelink/fixtures/fileset-<build>-symbols.json", "three special pointer bindings"),
    ("scripts/data/ioaccelerator-base-abi-<build>.json", "GPU base class layout"),
    ("scripts/build-adreno740-accelerator.py", "MACOS_BUILDS lists the accepted builds"),
)

SKIP = re.compile(r"\.md$|^docs/|^NOTICE$|\.(png|jpg|gif|icns|efi|plist)$")
C_LIKE = {".c", ".cpp", ".h", ".m", ".mm", ".swift"}
C_COMMENT = re.compile(r"/\*.*?\*/|(?<!:)//[^\n]*", re.S)
HASH_COMMENT = re.compile(r"^\+?[ \t]*#(?!define|include|if)[^\n]*|[ \t]# [^\n]*", re.M)


def without_comments(rel: str, text: str) -> str:
    """The text with its comments blanked; line numbers stay."""
    pattern = C_COMMENT if Path(rel).suffix in C_LIKE else HASH_COMMENT
    return pattern.sub(lambda m: "\n" * m[0].count("\n"), text)


def build() -> str:
    board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
    return board["board"]["os_profile"].rsplit("-", 1)[-1]


def other_builds() -> list[str]:
    board = tomllib.loads((ROOT / "board/opd2515/board.toml").read_text())
    return [profile.rsplit("-", 1)[-1] for profile in board.get("os_overrides", {})]


def tracked() -> list[str]:
    out = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z", "--cached", "--others", "--exclude-standard"],
                         capture_output=True, text=True, check=True, stdin=subprocess.DEVNULL)
    return sorted({p for p in out.stdout.split("\0") if p and not SKIP.search(p)})


def _load(rel: str):
    spec = importlib.util.spec_from_file_location("pins_" + Path(rel).stem, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    # These modules select their values at import. The inventory starts with board.toml's default.
    previous = os.environ.get("OPD_OS_BUILD")
    os.environ["OPD_OS_BUILD"] = build()
    try:
        spec.loader.exec_module(mod)
    finally:
        if previous is None:
            del os.environ["OPD_OS_BUILD"]
        else:
            os.environ["OPD_OS_BUILD"] = previous
    return mod


def windows() -> dict[str, dict]:
    return {w["name"]: w for w in _load("scripts/build_shngroot.py").PINNED_WINDOWS}


def scan(name: str, values: list[str]) -> dict[str, tuple[list[int], int]]:
    """File -> (line numbers of code uses, count of comment lines)."""
    needles = [name, *values]
    out = {}
    for rel in tracked():
        path = ROOT / rel
        try:
            text = path.read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue
        if name not in rel and not any(n in text for n in needles):
            continue
        mentions = sum(any(n in line for n in needles) for line in text.split("\n"))
        code = [i for i, line in enumerate(without_comments(rel, text).split("\n"), 1) if any(n in line for n in needles)]
        comments = mentions - len(code)
        if name in Path(rel).name and not code:
            code = [1]
        if code or comments:
            out[rel] = (code, comments)
    return out


def disagreements(name: str) -> list[str]:
    """Copies of one pinned value that are not equal."""
    out = []
    ref = windows()
    other = {w["name"]: w for w in _load("scripts/prepare_runtime_inputs.py").PINNED_ROOT_WINDOWS}
    for window, w in ref.items():
        for key in ("volume_uuid", "image_bytes", "blocks", "image_sha256", "table_sha256"):
            if other.get(window, {}).get(key) != w[key]:
                out.append(f"prepare_runtime_inputs.py {window}.{key} differs from build_shngroot.py")
    kernel = _load("scripts/ota_local_build.py").DEFAULT_KERNELCACHE_PIN
    if kernel not in (ROOT / "board/opd2515/scripts/build-opd2515-drivers.py").read_text():
        out.append("build-opd2515-drivers.py does not pin the kernelcache of ota_local_build.py")
    for path in sorted((ROOT / "board/opd2515/scripts").glob(f"*-{name}.json")):
        pin = json.loads(path.read_text()).get("kernelcache_sha256")
        if pin is not None and pin != kernel:
            out.append(f"{path.name} was read from another kernelcache than ota_local_build.py pins")
    return out


def other_build_problems(name: str) -> list[str]:
    """What is missing or unequal for a build of [os_overrides]."""
    out = []
    # The script needs modules of the UniXNU checkout, so its table is read without loading it.
    tree = ast.parse((ROOT / "board/opd2515/scripts/build-opd2515-drivers.py").read_text())
    drivers = next(ast.literal_eval(n.value) for n in tree.body
                   if isinstance(n, ast.Assign) and getattr(n.targets[0], "id", "") == "BUILDS")
    if name not in drivers:
        return [f"build-opd2515-drivers.py BUILDS has no {name}"]
    for rel in (r for r in FILES if "{build}" in r):
        path = ROOT / rel.replace("{build}", name)
        if not path.is_file():
            out.append(f"{path.relative_to(ROOT)} does not exist")
            continue
        pin = json.loads(path.read_text()).get("kernelcache_sha256")
        if pin is not None and pin != drivers[name][0]:
            out.append(f"{path.name} was read from another kernelcache than build-opd2515-drivers.py pins")
    # Each script selects its pins while it is loaded.
    code = ("import json, sys; sys.path.insert(0, sys.argv[1]); import build_shngroot as b, prepare_runtime_inputs as p, ota_local_build as ota; "
            "print(json.dumps([{w['name']: [w[k] for k in ('volume_uuid', 'image_bytes', 'blocks', 'image_sha256', 'table_sha256')] "
            "for w in x} for x in (b.PINNED_WINDOWS, p.PINNED_ROOT_WINDOWS)] + [ota.DEFAULT_KERNELCACHE_PIN]))")
    run = subprocess.run([sys.executable, "-c", code, str(ROOT / "scripts")], capture_output=True, text=True,
                         env={**os.environ, "OPD_OS_BUILD": name}, stdin=subprocess.DEVNULL)
    if run.returncode:
        out.append(f"build_shngroot.py, prepare_runtime_inputs.py or ota_local_build.py does not support {name}")
    else:
        a, b, kernel = json.loads(run.stdout)
        if kernel != drivers[name][0]:
            out.append(f"ota_local_build.py pins a different kernelcache for {name} than build-opd2515-drivers.py")
        if a != b:
            out.append(f"the {name} windows of prepare_runtime_inputs.py differ from build_shngroot.py")
    listed = {rel.replace("{build}", name) for rel in FILES} | set(EXTRA_FILES)
    out += [f"{rel}:{code[0]}: uses build {name} but is not in scripts/os_build_pins.py" for rel, (code, _) in scan(name, []).items()
            if code and rel not in listed and rel != "scripts/os_build_pins.py"]
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args(argv)
    name = build()
    values = [w[k] for w in windows().values() for k in ("volume_uuid", "image_sha256", "table_sha256")]
    files = {rel.replace("{build}", name): kinds for rel, kinds in FILES.items()}
    found = scan(name, values)
    unlisted = [rel for rel, (code, _) in found.items() if code and rel not in files]
    problems = [f"{rel}:{found[rel][0][0]}: uses build {name} but is not in scripts/os_build_pins.py FILES" for rel in unlisted]
    problems += [f"{rel}: listed in scripts/os_build_pins.py FILES but does not exist" for rel in files if not (ROOT / rel).is_file()]
    problems += disagreements(name)
    for other in other_builds():
        problems += other_build_problems(other)
    if not args.check:
        for kind in (FIXUP, VALUE, ABI, NAME, RULE, TEST):
            print(f"\n{kind}")
            for rel, kinds in files.items():
                if kinds[0] == kind and rel in found:
                    more = f" (also: {', '.join(k.split(':')[0] for k in kinds[1:])})" if len(kinds) > 1 else ""
                    lines = found[rel][0]
                    print(f"  {rel}: {len(lines)} line(s), first at {lines[0] if lines else '-'}{more}")
        print("\nverify again: comments that cite this build as evidence")
        for rel, (_, comments) in found.items():
            if comments:
                print(f"  {rel}: {comments} line(s)")
        print("\nin the UniXNU checkout")
        for path, what in UNIXNU:
            print(f"  {path}: {what}")
    for p in problems:
        print(f"PROBLEM {p}")
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
