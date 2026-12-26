#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Keep the restart-to-Android entry when unixnu.toml is written again from the template.

    keep_unixnu_android.py <installed unixnu.toml> <new unixnu.toml> <\\EFI\\UniXNU directory>

`[boot] android` names the efi entry that UniXNU starts once when macOS asked to restart to
Android (board/opd2515/unixnu-patches). That entry starts ABL_normal.efi, which comes from the
tablet's /mnt/vendor/persist/efisp/ and differs between firmware versions, so the repository
template cannot carry it. scripts/deploy_esp_kernel.sh --slot stable replaces unixnu.toml with the
template; it runs this first, so the new file keeps the key and its entry.

They are kept only when the installed entry is still usable: type "efi", no confirm, and its
file present under the UniXNU directory. Otherwise the new file stays as the template made it and
the reason is printed. The new file is rewritten in place only when something is added.
"""
from __future__ import annotations

import json
import re
import sys
import tomllib
from pathlib import Path, PureWindowsPath


def _toml_value(value: object) -> str | None:
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, str):
        return json.dumps(value, ensure_ascii=True)
    return None


def _entry_block(entry: dict) -> str | None:
    lines = ["[[entry]]"]
    for key, value in entry.items():
        literal = _toml_value(value)
        if literal is None or not re.fullmatch(r"[A-Za-z0-9_-]+", key):
            return None
        lines.append(f"{key} = {literal}")
    return "\n".join(lines) + "\n"


def _set_boot_key(text: str, key: str, literal: str) -> str | None:
    lines = text.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if line.split("#", 1)[0].strip() == "[boot]":
            lines.insert(i + 1, f"{key} = {literal}\n")
            return "".join(lines)
    return None


def carry_android(new_text: str, old_text: str, unixnu_dir: Path | None) -> tuple[str, str]:
    """new_text with the installed [boot] android key and its entry added, and what was done."""
    try:
        old = tomllib.loads(old_text)
    except tomllib.TOMLDecodeError as exc:
        return new_text, f"installed unixnu.toml does not parse ({exc}); [boot] android not kept"
    new = tomllib.loads(new_text)

    android = old.get("boot", {}).get("android") if isinstance(old.get("boot"), dict) else None
    if not isinstance(android, str) or not android:
        return new_text, "installed unixnu.toml has no [boot] android"
    if isinstance(new.get("boot"), dict) and "android" in new["boot"]:
        return new_text, f"new unixnu.toml already sets [boot] android = {new['boot']['android']!r}"

    found = [e for e in old.get("entry", []) if isinstance(e, dict) and e.get("id") == android]
    if not found:
        return new_text, f"[boot] android {android!r} names no entry; not kept"
    entry = found[0]
    if entry.get("type") != "efi" or "confirm" in entry or not isinstance(entry.get("path"), str):
        return new_text, f"entry {android!r} is not an efi entry without confirm; not kept"
    if unixnu_dir is not None:
        rel = PureWindowsPath(entry["path"])
        if rel.is_absolute() or rel.drive or rel.root or ".." in rel.parts or not (unixnu_dir.joinpath(*rel.parts)).is_file():
            return new_text, f"entry {android!r}: {entry['path']} is not under {unixnu_dir}; not kept"

    text = new_text
    same_id = [e for e in new.get("entry", []) if isinstance(e, dict) and e.get("id") == android]
    if same_id:
        if same_id[0] != entry:
            return new_text, f"new unixnu.toml has a different entry {android!r}; [boot] android not kept"
    else:
        block = _entry_block(entry)
        if block is None:
            return new_text, f"entry {android!r} has values this script does not copy; not kept"
        text = text.rstrip("\n") + "\n\n" + block

    updated = _set_boot_key(text, "android", json.dumps(android, ensure_ascii=True))
    if updated is None:
        return new_text, "new unixnu.toml has no [boot] table; [boot] android not kept"
    check = tomllib.loads(updated)
    kept = [e for e in check.get("entry", []) if e.get("id") == android]
    if check["boot"].get("android") != android or kept[:1] != [entry]:
        return new_text, "could not add [boot] android cleanly; not kept"
    return updated, f"kept [boot] android = {android!r} and its entry ({entry['path']})"


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    old_path, new_path, unixnu_dir = Path(argv[1]), Path(argv[2]), Path(argv[3])
    new_text = new_path.read_text(encoding="utf-8")
    text, note = carry_android(new_text, old_path.read_text(encoding="utf-8"), unixnu_dir)
    if text != new_text:
        new_path.write_text(text, encoding="utf-8")
    print(f"unixnu.toml: {note}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
