# UniXNU boot picker

`UniXNUPicker.efi` shows the entries of `unixnu.toml` as startup disks, in the
manner of the Mac startup manager: "Macintosh HD" for the default xnu entry,
"Android" for the `ABL_normal.efi` entry, other efi entries as plain disks,
and Restart, Shut Down and Boot Menu as buttons. A ring around the start button
counts down to the default. Volume keys move the highlight, the power key
starts it, the first key stops the countdown.

It is UniXNU built with `PcdUniXNUPickerMode`
(`board/opd2515/unixnu-patches/0002-boot-picker.patch`). The UniXNU menu that
BDS starts (`persist/efisp/UniXNU.efi`) starts it as an ordinary `type = "efi"`
entry, so nothing in efisp, abl or the boot slots changes.

## How it fits the boot chain

- **Configuration.** The picker reads the same `\EFI\UniXNU\unixnu.toml`, so
  kernel arguments written by the updater apply to it at once. Its own settings
  come from the entry's `args` (the image's load options), never from new toml
  keys, which the release `UniXNU.efi` would report as errors:
  - `default=<id>`: the entry the countdown starts (an entry without `confirm`);
  - `rotate=0|90|180|270`: turns the picture on the panel.
- **Itself.** An entry whose path is the running image on its own volume is left
  out of the picker and refused at boot. When the toml default names the
  picker, the picker counts down to `default=` or, without it, to the first
  xnu entry that is not the fallback.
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
- **Fallback.** No graphics console, or a screen too small for the fixed-size
  text (landscape under about 1080 pixels high): the text menu runs instead.

## Build and preview on the Mac

```sh
OPD_OS_BUILD=26C91 bash scripts/setup_build.sh          # applies unixnu-patches/*
(cd work/UniXNU && ./unixnu package --os macos-27.3.1-26C91)
#   .../package/Build/Out/AARCH64-DEBUG/UniXNUPicker.efi next to UniXNU.efi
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
   args = "default=macos-next"
   ```

   Keep `timeout = 3` and `default = "macos-next"`. Parse it with
   `python3 -c 'import tomllib,sys; tomllib.load(open(sys.argv[1],"rb"))'`,
   then boot it in QEMU with the built `UniXNUPicker.efi`
   (`qemu-system-aarch64 -M virt` with the edk2 firmware of Homebrew's qemu and
   a FAT image holding the same `\EFI\UniXNU` layout): the old menu must list
   "Startup Disk" last and the picker must open from it.
3. **Write p17 from macOS, as root**, the way the updater does:

   ```sh
   DEV=/dev/$(ioreg -r -c Opd2515EspBlockDevice -l | awk -F'"' '/"BSD Name" = /&&!n{n=$4} END{print n}')
   sysctl kern.opd2515.esp_rw_lease=180; mkdir -p /private/tmp/opd-esp-rw
   diskutil mount -mountOptions nobrowse -mountPoint /private/tmp/opd-esp-rw "$DEV"
   E=/private/tmp/opd-esp-rw/EFI/UniXNU
   mkdir -p "$E/Picker"
   cp UniXNUPicker.efi "$E/Picker/UniXNUPicker.efi.tmp" && mv "$E/Picker/UniXNUPicker.efi.tmp" "$E/Picker/UniXNUPicker.efi"
   cp unixnu.toml.new "$E/unixnu.toml.tmp" && mv "$E/unixnu.toml.tmp" "$E/unixnu.toml"
   shasum -a 256 "$E/Picker/UniXNUPicker.efi" "$E/unixnu.toml"     # must match the Mac copies
   sync; diskutil unmount "$DEV"; sysctl kern.opd2515.esp_rw_lease=0
   ```

4. **Boot and choose it by hand.** In the old menu press a volume key within the
   3 seconds, move to "Startup Disk", press the power key. Then:
   - the picture is upright and fills the panel (if not, set `rotate=` in
     `args` and repeat step 3 for the toml only);
   - the countdown starts Macintosh HD (`macos-next`) after 3 s, and macOS
     confirms the boot as usual (`kern.opd2515.boot_guard` clean afterwards);
   - each option once: Android (boots Android), Restart, Shut Down, Boot Menu
     (back to the text menu, which then boots macOS);
   - a key stops the countdown; with the countdown stopped, 2 minutes idle
     neither resets nor boots anything;
   - choose the picker five times in a row, back through Boot Menu each time.
5. **Rollback** at any point: from macOS (step 3's mount) copy the saved
   `unixnu.toml` back; `Picker/UniXNUPicker.efi` can stay, nothing starts it.
   If macOS does not come up: let the old menu count down (its default is
   unchanged), or pick an entry in it; the BDS menu (Vol+) still reaches
   Normal Boot. `fastboot boot` is not part of this test.

Making the picker the default needs the updater and the deploy script to keep
the entry and the default across a stable rewrite of `unixnu.toml`; until then
it stays an entry chosen by hand.
