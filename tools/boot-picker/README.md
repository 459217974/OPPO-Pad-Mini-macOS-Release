# UniXNU boot picker

`UniXNUPicker.efi` shows the entries of `unixnu.toml` as startup disks, in the
manner of the Mac startup manager: "Macintosh HD" for the default xnu entry,
"Android" for the `ABL_normal.efi` entry, other efi entries as plain disks,
and Restart, Shut Down and Boot Menu as buttons. A ring around the start button
counts down to the default. Volume keys move the highlight, the power key
starts it, the first key stops the countdown. Boot Menu opens the text boot
menu inside the picker; its last entry, "Startup Disk", comes back.

It is UniXNU built with `PcdUniXNUPickerMode`
(`board/opd2515/unixnu-patches/0002-boot-picker.patch`). The UniXNU menu that
BDS starts (`persist/efisp/UniXNU.efi`) starts it as an ordinary `type = "efi"`
entry, so nothing in efisp, abl or the boot slots changes.

## How it fits the boot chain

- **Configuration.** The picker reads the same `\EFI\UniXNU\unixnu.toml`, so
  kernel arguments written by the updater apply to it at once. Its own settings
  come from the entry's `args` (the image's load options), never from new toml
  keys, which the release `UniXNU.efi` would report as errors:
  - `rotate=0|90|180|270`: turns the picture on the panel;
  - `default=<id>`: read only when `[boot] default` names the picker itself
    (see below). Otherwise the countdown starts `[boot] default`, the key the
    updater rewrites on stage, rollback and promote, and `default=` is
    ignored with a log line;
  - `timeout=<seconds>` (`-1` waits for a key, `0` to `60`): the picker's
    countdown, under the same rule as `default=`. Otherwise the countdown is
    `[boot] timeout`, except that a `[boot] timeout` of 0 becomes 5 s in the
    picker: 0 tells the first UniXNU to boot its default at once, and the
    picker only runs because it is that default or because someone chose it.
- **Itself.** An efi entry whose path is the running image's file path is left
  out of the picker and refused at boot. The picker compares the path alone
  (case and `/` or `\` do not matter), on any volume, and takes its own path
  from the file path nodes of its loaded image, so a firmware that leaves the
  whole device path there changes nothing. The UniXNU build also requires its
  own volume. The picker logs `picker: running from <path>; [boot] default
  is (not) the picker`. When the toml default names the
  picker, the picker counts down to `default=` (an entry without `confirm`)
  or, without it, to the first xnu entry that is not the fallback.
- **Boot Guard** runs in full in both instances. The first UniXNU writes the
  cell only when it trips (the picker then also reads "tripped" and counts down
  to the fallback) or when it launches an xnu entry (it launches the picker, an
  efi entry, instead). The picker writes the cell when it launches xnu, so each
  attempt is counted once.
- **Restart-to-Android requests** (`[boot] android`) are handled by the first
  UniXNU only; the picker leaves the register alone.
- **Slices, drivers, ACPI tables** stay those the first UniXNU installed.
- **Tethered boot.** A UniXNU started by UniXNU finds the boot ramdisk the
  first one published (by its fixed device path) instead of failing, and skips
  Boot Guard as the first one does.
- **Memory.** The frame buffers (a full screen each, two or three of them) are
  freed before the picker returns, so none of them is left allocated when the
  chosen entry starts or when Boot Menu goes back to the first UniXNU.
- **Fallback.** No graphics console, or a screen too small for the fixed-size
  text (landscape under about 1080 pixels high): the text menu runs instead.
- **The screen.** The picker turns the screen black as soon as it starts, so
  firmware text or the first UniXNU's frame does not stay up while it reads
  the toml, and again right before an entry starts. While an xnu entry starts,
  the text console (`gST->ConOut`, `gST->StdErr`) writes to the serial port
  only, so DarwinBoot's log does not cover the screen; xnu then takes over the
  black screen. `-v` in the entry's `args` keeps the log on the screen.
  `ConsoleOutHandle` is left alone (DarwinBoot finds the GOP through it).
- **Boot Menu** toggles between the disks and the text boot menu, both drawn
  by the picker; the picker never returns to the first UniXNU, which may be
  hidden (`[ui] console = "none"`, below). The picker itself reads
  `console = "none"` as `"auto"`.
- **Start-up cost.** The picker does not connect controllers again (the first
  UniXNU did during the same boot) and turns a rotated frame onto the panel in
  32x32 blocks. In QEMU (1680x2520, `rotate=90`) it shows its first frame
  about 0.15 s after it starts, the first UniXNU takes about 0.17 s before
  that.

## Build and preview on the Mac

```sh
OPD_OS_BUILD=26C91 bash scripts/setup_build.sh          # applies unixnu-patches/*
(cd work/UniXNU && ./unixnu package --os macos-27.3.1-26C91)
#   .../package/Build/Out/AARCH64-DEBUG/UniXNUPicker.efi next to UniXNU.efi
#   build the picker for the tablet with -b RELEASE (package/build.sh), which
#   leaves out DEBUG() output on StdErr: .../Build/Out/AARCH64-RELEASE/
python3 tools/boot-picker/render_preview.py             # PNG frames in out/boot-picker-preview
python3 tests/test_unixnu_boot_picker.py
```

`PickerFont.h` is generated from Noto Sans CJK SC (OFL-1.1, Sans/SubsetOTF/SC of
`notofonts/noto-cjk`):

```sh
python3 tools/boot-picker/gen_picker_font.py --regular NotoSansSC-Regular.otf \
    --medium NotoSansSC-Medium.otf --out PickerFont.h
```

## Device test: the picker as a non-default entry

The text menu stays the default; the picker is chosen by hand at boot. Nothing
is written outside `unixnu_esp` (p17). Rollback is copying the saved
`unixnu.toml` back.

1. **Check, read only, in macOS on the tablet.** Active slot `_b` marked
   successful at the last check; `sysctl kern.opd2515.boot_guard` shows no
   pending or tripped state; list `\EFI\UniXNU` with sha256 and confirm
   `Tools/ABL_normal.efi` is there; copy `unixnu.toml` to the Mac (not to
   `/tmp` on the tablet, which a reboot clears).
2. **Check the new toml on the Mac.** Append to a copy:

   ```toml
   [[entry]]
   id = "picker"
   title = "Startup Disk"
   type = "efi"
   path = "Picker/UniXNUPicker.efi"
   ```

   No `args`: the picker then counts down to `[boot] default`, the same entry
   as the old menu, and follows the updater when it rewrites it. Keep
   `timeout = 3` and `default = "macos-next"`. Parse it with
   `python3 -c 'import tomllib,sys; tomllib.load(open(sys.argv[1],"rb"))'`,
   then boot it in QEMU with the built `UniXNUPicker.efi`
   (`qemu-system-aarch64 -M virt` with the edk2 firmware of Homebrew's qemu and
   a FAT image holding the same `\EFI\UniXNU` layout): the old menu must list
   "Startup Disk" last and the picker must open from it.
3. **Write p17 from macOS, as root, in bash** (`sudo bash`), the way the
   updater does (`OPDUpdaterSystem.swift`, physical p17 branch): unmount an
   existing FSKit mount first, check that the mount really is p17, compare
   what was written, run `fsck_msdos -n` after unmounting. The script stops at
   the first failure and always drops the lease.

   ```sh
   set -euo pipefail
   PICKER=./UniXNUPicker.efi NEW=./unixnu.toml.new   # the Mac copies, checked in step 2
   BSD=$(ioreg -r -c Opd2515EspBlockDevice -l | awk -F'"' '/"BSD Name" = /&&!n{n=$4} END{print n}')
   [ -n "$BSD" ] || { echo "no p17 block device"; exit 1; }
   DEV=/dev/$BSD M=/private/tmp/opd-esp-rw
   if mount | grep -q "^$DEV on "; then diskutil unmount force "$DEV"; fi
   sysctl kern.opd2515.esp_rw_lease=180
   trap 'sysctl kern.opd2515.esp_rw_lease=0' EXIT
   sleep 0.4                                        # Writable=Yes reaches IOMedia
   mkdir -p "$M"
   diskutil mount -mountOptions nobrowse -mountPoint "$M" "$DEV"
   mount | grep -q "^$DEV on $M " || { echo "p17 is not mounted on $M"; exit 1; }
   E=$M/EFI/UniXNU
   [ -f "$E/unixnu.toml" ] && [ -f "$E/Tools/ABL_normal.efi" ] || { echo "not the expected p17 layout"; exit 1; }
   mkdir -p "$E/Picker"
   cp "$PICKER" "$E/Picker/UniXNUPicker.efi.tmp" && mv "$E/Picker/UniXNUPicker.efi.tmp" "$E/Picker/UniXNUPicker.efi"
   cp "$NEW" "$E/unixnu.toml.tmp" && mv "$E/unixnu.toml.tmp" "$E/unixnu.toml"
   cmp "$PICKER" "$E/Picker/UniXNUPicker.efi"; cmp "$NEW" "$E/unixnu.toml"
   shasum -a 256 "$E/Picker/UniXNUPicker.efi" "$E/unixnu.toml"
   sync
   diskutil unmount "$DEV" || diskutil unmount force "$DEV"
   fsck_msdos -n "/dev/r$BSD"
   ```

   Any failure after the mount: do not reboot. Mount again and compare
   `unixnu.toml` with the saved copy, copying it back if it differs (step 5).

4. **Boot and choose it by hand.** In the old menu press a volume key within the
   3 seconds, move to "Startup Disk", press the power key. Then:
   - the picture is upright and fills the panel (if not, add
     `args = "rotate=90"` (or 180, 270) to the entry and repeat step 3);
   - the countdown starts Macintosh HD (`macos-next`) after 3 s, and macOS
     confirms the boot as usual (`kern.opd2515.boot_guard` clean afterwards);
   - each option once: Android (boots Android), Restart, Shut Down, Boot Menu
     (back to the text menu, which then boots macOS);
   - a key stops the countdown; with the countdown stopped, 2 minutes idle
     neither resets nor boots anything;
   - choose the picker five times in a row, back through Boot Menu each time.
5. **Rollback** at any point: from macOS (step 3, with the saved toml as
   `NEW`) copy the saved `unixnu.toml` back; `Picker/UniXNUPicker.efi` can
   stay, nothing starts it. If macOS does not come up: let the old menu count
   down (its default is unchanged), or pick an entry in it.
6. **Recovery if p17's `unixnu.toml` cannot be read.** The release
   `UniXNU.efi` then runs its built-in menu (Return to firmware, Restart,
   Power off, Tools), which has no macOS entry, so macOS cannot be used to
   copy the toml back. In order:
   - Vol+ at power-on → BDS menu → Normal Boot → Android. With root ADB, mount
     p17 read-write and copy the saved toml back as in
     `docs/UPGRADE_GUIDE.md` (method 1C). Choosing Normal Boot makes it the
     BDS default; choose the macOS item in the BDS menu once afterwards.
   - BDS menu → Enter Fastboot → `fastboot boot` of a memory-only image
     (`docs/BOOT_GUIDE.md`): the configuration in its ramdisk takes precedence
     over p17, macOS starts, and step 3 copies the toml back. Do not retry in
     the same fastboot session if no USB serial appears within 20 s.

   Neither path writes efisp, abl or the slots. Outside this recovery,
   `fastboot boot` is not part of the test.

## The picker as the default

The first UniXNU then starts the picker at once and the picker counts down:

```toml
[boot]
timeout = 0
default = "picker"
fallback = "macos-stable"
max_failures = 2

[[entry]]
id = "picker"
title = "Startup Disk"
type = "efi"
path = "Picker/UniXNUPicker.efi"
args = "default=macos-next timeout=3 rotate=90"
```

```toml
[ui]
scale = 4
console = "none"
```

The other `[boot]` keys and entries stay as they are.

- **What shows at power-on.** With `console = "none"` the release
  `UniXNU.efi` draws nothing; DarwinBoot, which it loads, prints one line
  (`DARWINBOOT: loader v2 installed`) on the text console. The picker then
  turns the screen black and shows its first frame. Without `console =
  "none"` the release `UniXNU.efi` draws its menu frame once even with
  `timeout = 0`, until the picker starts.
- **After a choice** the screen stays black until the entry draws: for macOS
  until xnu takes the display, for Android until ABL does. DarwinBoot's
  text output does not show then (the picker hands it a text console that
  writes to the UEFI serial port only). The log stays on the screen instead
  when:
  - the entry was chosen in Boot Menu (the text boot menu says so in its
    footer), which is the way to see the log of `macos-stable` or
    `macos-next` on the tablet;
  - Boot Guard counted an unconfirmed start of next (fail count above 0)
    and the entry is not the fallback, so a next that just failed shows its
    log on the retry;
  - Boot Guard has tripped;
  - the entry's `args` contain `-v`.
- **Boot Menu** opens the text boot menu inside the picker, without a
  countdown; it waits for a key (the volume keys count as an input device).
  "Startup Disk", its last entry, comes back to the disks.
- **Boot Guard.** Before a trip, the picker arms the cell when it boots xnu,
  as with the picker as an ordinary entry. After a trip the first UniXNU
  boots the fallback directly on every start, with neither the picker nor the
  text menu, until the cell is cleared: macOS confirming a stable boot keeps
  "tripped". A trip needs `max_failures` (2) unconfirmed starts of next in a
  row, and a forced power-off (holding the power key) before macOS confirms
  counts as one, so two of them in a row while testing trip it. To get the
  picker back:
  - next is fine (the trip came from forced power-offs): as root in macOS,
    `sysctl kern.opd2515.boot_guard_confirm=2`. The toml is not touched; the
    next start shows the picker and counts down to next, which again gets
    `max_failures` tries;
  - next is broken: `opd-updater rollback` with an updater that keeps the
    picker default (it writes `default=macos-stable` into the picker's args
    and clears the cell). An older updater's rollback replaces
    `[boot] default` instead, and the picker stays away until the toml is
    edited back.
  Android stays reachable through the BDS menu (Vol+ at power-on), which then
  makes Normal Boot the BDS default.
- **A missing or failing picker stops the boot.** If
  `Picker/UniXNUPicker.efi` is missing or does not load, the first UniXNU
  runs its menu without a countdown and waits for a key; nothing boots
  unattended. With `console = "none"` that menu is not drawn: the screen
  shows whatever was there before (firmware logo or text) and keys still
  work. The first key puts the highlight on `[boot] default`, then moves it
  by one, wrapping around the entry order of the toml (`macos-stable`,
  `macos-next`, `reset`, `shutdown`, `tools`, `opd-android`, `picker`):
  - Boot Guard not tripped (default is the picker, the last entry): Vol-
    then power starts `macos-stable`, Vol- Vol- then power `macos-next`,
    Vol+ then power `opd-android`.
  - Boot Guard tripped (default is the fallback, `macos-stable`, the first
    entry; the menu waits only after stable came back with an error): Vol-
    then power starts `macos-next`, Vol+ then power the picker, which shows
    itself if its file loads.

  The deploy and OTA scripts do not
  copy the picker, so keep it in place when p17 is rewritten. Changing this
  needs the first UniXNU (`persist/efisp/UniXNU.efi`), which stays the release
  build.
- **The updater.** `OPDUnixnuToml` sees the picker as the default
  (`pickerDefaultEntry`) and works with the entry it boots (`startEntry`): the
  picker's `default=`, or the first xnu entry that is not the fallback.
  Stage, rollback and promote leave `[boot] default = "picker"` and write the
  slot into the picker's `default=`; `stageNextArgs` takes the hand-added
  arguments of that slot, never the picker's `args`. An updater whose
  `OPDUnixnuToml` has no `startEntry` replaces `[boot] default` (the picker
  then does not start, and with `timeout = 0` the text menu shows only after
  a failed boot) and, on stage, adds `default=`, `timeout=` and `rotate=` to
  the next kernel's boot-args while dropping the arguments added by hand to
  `macos-next`. With such an updater installed, do not stage, roll back or
  promote while the picker is the default. `scripts/prepare_esp_upgrade.py` resolves the entry
  that starts now the same way (`start_entry`); its `--os-change first-boot`
  refuses a picker default, and `--os-change finish` sets
  `[boot] default = "macos-stable"`, which replaces the picker.
- **Before installing it.** Every tool that writes this toml must know the
  picker default, or it mixes `default=`, `timeout=` and `rotate=` into the
  next kernel's boot-args and drops the arguments added by hand: the updater
  on the tablet (`OPDUnixnuToml.startEntry`) and, on the Mac,
  `scripts/prepare_esp_upgrade.py` (`start_entry`) with
  `scripts/deploy_esp_kernel.sh`, which calls it. Use a checkout that has
  them, and install such an updater on the tablet first; until then, do not
  stage, roll back, promote or run those scripts against the tablet.
- **Install order:** `Picker/UniXNUPicker.efi` first, then `unixnu.toml`, and
  reboot only after both compare equal to the Mac copies (the step 3 script
  copies in this order and stops at the first failure). A picker without
  `timeout=` support takes `timeout = 0` from the toml and boots its
  `default=` entry at once, so neither the picker nor Boot Menu shows. A
  picker that does not read `console = "none"` as `"auto"` runs headless
  under it: the countdown still boots `default=`, but nothing shows and
  Boot Menu goes back to the hidden first UniXNU. Only `UniXNUPicker.efi` goes to p17; `persist/efisp/UniXNU.efi`
  stays the release build.
- **First start with someone present.** Two things QEMU cannot show:
  - the countdown is 3 s. With 5 s and a "Startup Disk" tile in the picker,
    the picker did not recognise its own entry: it then counts down to
    `[boot] default`, the picker, and starts it again, so nothing boots
    unattended. Choose a disk by hand and put `default = "macos-next"`,
    `timeout = 3` back;
  - the picker writes Boot Guard: after the picker started stable by hand,
    `opd-updater status` shows slot stable; after it started next by its
    countdown, slot next. Otherwise starts through the picker are not
    counted and a broken next is not caught.
- **Rollback to the text menu as the default:** set `timeout = 3` and
  `default = "macos-next"` again (or `"macos-stable"`); the picker entry may
  keep its args, which are then ignored.
- **Rollback to an older picker:** put back a `unixnu.toml` without
  `console = "none"` first (or both files in one go), then the older
  `UniXNUPicker.efi`. An older picker under `console = "none"` runs
  headless: after its countdown it starts `default=` with nothing on the
  screen, and its Boot Menu returns to the hidden first UniXNU.
