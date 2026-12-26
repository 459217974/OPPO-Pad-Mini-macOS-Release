#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# Change a tablet from macOS 27.3 (26C5035r) to 27.3.1 (26C91) from the computer, without pressing a key on the tablet.
# docs/UPGRADE_GUIDE.md section 8 describes the same change with the boot menus chosen by hand.
#
# How the tablet gets to Android and back without keys:
#   - The installed BDS.efi starts its saved default, `macOS 27.3` (UniXNU.efi), and has no one-shot switch to Android.
#   - UniXNU starts EFI applications from its own volume (`type = "efi"`). `to-android` copies the tablet's ABL_normal.efi
#     to EFI/UniXNU/Tools/ on unixnu_esp, adds the entry `opd-android` and makes it `default` and `fallback`: UniXNU
#     starts Android, and BDS keeps `macOS 27.3` as its default because its own menu was not used.
#   - In Android, `android` writes the new Next kernel, the system disk and a unixnu.toml with `default = "macos-next"`;
#     `adb reboot` then goes BDS -> UniXNU -> macOS 27.3.1.
#   - That unixnu.toml has `fallback = "opd-android"` and `max_failures = 2`: when 27.3.1 does not reach a running
#     WindowServer twice (Boot Guard, `boot-guard-timeout=600`), UniXNU starts Android, where `rollback` runs.
#
# Commands, in order (`all` runs the first four):
#   preflight    read only: checks the inputs, reads unixnu_esp from macOS, stages the Next kernel and unixnu.toml
#   to-android   from macOS: clears Boot Guard, adds the Android entry, restarts and waits for root ADB
#   android      in Android: backs up unixnu_esp, writes Next and the system disk (each compared first), restarts
#   verify       waits for macOS 27.3.1, its build and a confirmed Boot Guard
#   undo-trip    from macOS: puts back the unixnu.toml that to-android replaced
#   rollback     in Android: writes back the 26C5035r system disk, unixnu_esp and the original unixnu.toml
#
# Environment:
#   OPD_NEW_ROOT_IMG   shngroot-opd2515-26C91.img       (build_shngroot.py --verify must pass)
#   OPD_OLD_ROOT_IMG   shngroot-opd2515-26C5035r.img    (must equal the tablet's current system disk)
#   OPD_ABL_EFI        the tablet's /mnt/vendor/persist/efisp/ABL_normal.efi, and OPD_ABL_SHA256 its SHA-256
#   OPD_BOOT_IMG       27.3.1 boot image (default out/opd2515-boot-26C91-next.img); OPD_BOOT_SHA256 pins it if set
#   OPD_UPGRADE_DIR    where backups, staged files and logs stay (default ~/opd-upgrade-26c91)
#   PAD_SSH            command that runs its arguments on the tablet over ssh; without it the tablet's link-local
#                      address is found on the USB network (OPD_HOST_MAC) and PAD_USER@address is used
#   PAD_SERIAL         serial console (default /dev/cu.usbmodemOPD25151)
#
# Never use --init-data, never replace scratch-data.img: the Data volume stays and is bound to it.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${OPD_UPGRADE_DIR:-$HOME/opd-upgrade-26c91}"
BOOT_IMG="${OPD_BOOT_IMG:-$ROOT/out/opd2515-boot-26C91-next.img}"
PAD_SERIAL="${PAD_SERIAL:-/dev/cu.usbmodemOPD25151}"
OPD_HOST_MAC="${OPD_HOST_MAC:-02:4f:50:44:25:16}"
PAD_USER="${PAD_USER:-$USER}"
OS_LABEL="27.3.1 (26C91)"
OLD_BUILD=26C5035r
NEW_BUILD=26C91
ANDROID_ID=opd-android
ABL_REL=Tools/ABL_normal.efi

say()  { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" | tee -a "$WORK/upgrade.log" >&2; }
die()  { say "停止：$*"; exit 1; }
need() { [ -n "${!1:-}" ] || die "没有设置 $1"; }

mkdir -p "$WORK"

# --- tablet access ---------------------------------------------------------------------------------------------------

with_timeout() { local s=$1; shift; perl -e 'alarm shift; exec @ARGV' "$s" "$@"; }

serial_cmd() {   # serial_cmd <command> -> the console's answer; exit 3 when nothing answers
  python3 -I - "$PAD_SERIAL" "$1" <<'PY'
import os, select, sys, time, tty
try:
    fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
except OSError:
    sys.exit(3)
tty.setraw(fd)
def read(limit, quiet):
    end, last, buf = time.time() + limit, time.time(), b""
    while time.time() < end and not (buf and time.time() - last > quiet):
        if select.select([fd], [], [], 0.1)[0]:
            try:
                chunk = os.read(fd, 8192)
            except BlockingIOError:
                chunk = b""
            if chunk:
                buf, last = buf + chunk, time.time()
    return buf.decode("utf8", "replace")
read(0.3, 0.1)
os.write(fd, (sys.argv[2] + "\n").encode())
answer = read(4, 0.5)
print(answer)
sys.exit(0 if "[" in answer else 3)
PY
}

pad_addr() {     # link-local address of the tablet on the USB network, as addr%iface
  local ifc own
  ifc=$(ifconfig | awk -v mac="$OPD_HOST_MAC" '/^[a-z]/{i=$1; sub(":$","",i)} $1=="ether" && $2==mac {print i; exit}')
  [ -n "$ifc" ] || return 1
  own=$(ifconfig "$ifc" | awk '$1=="inet6" && $2 ~ /^fe80/ {sub("%.*","",$2); print $2}')
  ping6 -c 2 -i 0.3 "ff02::1%$ifc" 2>/dev/null \
    | awk -v own="$own" '/bytes from/ {a=$4; sub(/[,:]$/,"",a); sub("%.*","",a); if (a != own) {print a; exit}}' \
    | sed "s/\$/%$ifc/"
}

pad() {          # pad <remote command...>
  if [ -n "${PAD_SSH:-}" ]; then
    with_timeout "${PAD_TIMEOUT:-120}" ${PAD_SSH} "$@"
  else
    local addr
    addr=$(pad_addr) || true
    [ -n "$addr" ] || { say "USB 网络上找不到平板"; return 1; }
    with_timeout "${PAD_TIMEOUT:-120}" ssh -o BatchMode=yes -o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new \
      -o HostKeyAlias=opd-pad "$PAD_USER@$addr" "$@"
  fi
}

adb_root() { with_timeout "${ADB_TIMEOUT:-120}" adb shell -T "su -c '$1'" | tr -d '\r'; }

wait_adb() {     # wait_adb <seconds>: Android booted and `su` works
  local end=$((SECONDS + $1))
  while [ $SECONDS -lt $end ]; do
    if [ "$(adb get-state 2>/dev/null)" = device ] \
       && [ "$(with_timeout 20 adb shell getprop sys.boot_completed 2>/dev/null | tr -d '\r')" = 1 ] \
       && adb_root id 2>/dev/null | grep 'uid=0' >/dev/null; then
      return 0
    fi
    sleep 5
  done
  return 1
}

wait_adb_gone() { # after `adb reboot`: Android has gone away
  local end=$((SECONDS + 180))
  while [ "$(adb get-state 2>/dev/null)" = device ]; do
    [ $SECONDS -lt $end ] || die "adb reboot 之后 3 分钟 Android 还在"
    sleep 3
  done
}

wait_serial() {  # wait_serial <seconds>: macOS answers on the serial console
  local end=$((SECONDS + $1))
  while [ $SECONDS -lt $end ]; do
    [ -e "$PAD_SERIAL" ] && serial_cmd 'bootguard status' >/dev/null 2>&1 && return 0
    sleep 10
  done
  return 1
}

# --- unixnu_esp seen from macOS --------------------------------------------------------------------------------------

esp_dev() {
  pad "ioreg -r -c Opd2515EspBlockDevice -l | awk -F'\"' '/\"BSD Name\" = /{print \$4; exit}'" | tr -d '\r'
}

esp_read() {     # esp_read <dev> <out.img>: whole device, checked against a SHA-256 computed on the tablet
  # The USB network moves about 1 MB/s, so a 512 MiB copy takes minutes: an image already read
  # in this work directory with the same SHA-256 as the device is copied locally instead.
  local dev=$1 out=$2 there here cached
  there=$(PAD_TIMEOUT=120 pad "sudo -n dd if=/dev/r$dev bs=1m 2>/dev/null | shasum -a 256" | awk '{print $1}')
  [ -n "$there" ] || die "平板上算不出 unixnu_esp 的 SHA-256"
  for cached in "$WORK"/esp-backup/*.img "$WORK"/trip/*.img; do
    [ -f "$cached" ] && [ "$cached" != "$out" ] || continue
    if [ "$(shasum -a 256 "$cached" | awk '{print $1}')" = "$there" ]; then
      cp -f "$cached" "$out.part"; mv -f "$out.part" "$out"
      say "unixnu_esp 和 $(basename "$cached") 相同，直接用本机这份"
      return 0
    fi
  done
  PAD_TIMEOUT=1800 pad "sudo -n dd if=/dev/r$dev bs=1m 2>/dev/null" > "$out.part"
  here=$(shasum -a 256 "$out.part" | awk '{print $1}')
  [ -n "$there" ] && [ "$there" = "$here" ] || die "unixnu_esp 读出的内容与平板上算的 SHA-256 不同（$here / $there）"
  mv -f "$out.part" "$out"
}

esp_file() {     # esp_file <img> <path under EFI/UniXNU> <out>
  mcopy -n -o -i "$1" "::/EFI/UniXNU/$2" "$3"
}

esp_put() {      # esp_put <dev> <local file> <path under EFI/UniXNU> ...: replaces each file through a .tmp copy
  local dev=$1 remote=() i=0
  shift
  while [ $# -ge 2 ]; do
    pad "cat > /tmp/opd-upgrade-$i" < "$1" || die "不能把 $1 传到平板"
    remote+=("/tmp/opd-upgrade-$i" "$2")
    i=$((i + 1)); shift 2
  done
  pad "sudo -n /bin/bash -s -- $dev ${remote[*]}" <<'SH'
set -euo pipefail
DEV=$1; shift
MNT=/private/tmp/opd-esp-upgrade
release() { cd /; diskutil unmount "/dev/$DEV" >/dev/null 2>&1 || diskutil unmount force "/dev/$DEV" >/dev/null 2>&1 || true
            sysctl -w kern.opd2515.esp_rw_lease=0 >/dev/null 2>&1 || true; }
mkdir -p "$MNT"
diskutil unmount force "/dev/$DEV" >/dev/null 2>&1 || true
sysctl -w kern.opd2515.esp_rw_lease=120 >/dev/null
trap release EXIT
sleep 0.5
diskutil mount -mountOptions nobrowse -mountPoint "$MNT" "/dev/$DEV" >/dev/null
while [ $# -ge 2 ]; do
  dst="$MNT/EFI/UniXNU/$2"
  mkdir -p "$(dirname "$dst")"
  cp "$1" "$dst.tmp"
  mv -f "$dst.tmp" "$dst"
  shift 2
done
sync
diskutil unmount "/dev/$DEV" >/dev/null || diskutil unmount force "/dev/$DEV" >/dev/null
if ! fsck_msdos -n "/dev/r$DEV"; then echo "fsck_msdos found errors" >&2; exit 1; fi
echo ESP_WRITE_OK
SH
}

# --- unixnu.toml -----------------------------------------------------------------------------------------------------

toml_tool() {    # toml_tool trip|safety|keys|default <src> [dst]
  python3 -I - "$ANDROID_ID" "$ABL_REL" "$@" <<'PY'
import re, sys, tomllib
android, abl, mode, src = sys.argv[1:5]
text = open(src, encoding="utf-8").read()
want = tomllib.loads(text)
boot = want.get("boot")
entries = want.get("entry", [])
if not isinstance(boot, dict):
    sys.exit("unixnu.toml has no [boot] table")
if mode == "default":
    print(boot.get("default", ""))
    sys.exit(0)
if mode == "keys":
    default = next((e for e in entries if e.get("id") == boot.get("default")), None)
    if default is None or default.get("type") != "xnu":
        sys.exit(f"the default entry {boot.get('default')!r} is not an xnu entry")
    print(boot["default"], *sorted({t.split("=", 1)[0] for t in default["args"].split()}))
    sys.exit(0)
entry = {"id": android, "title": "Android (ABL_normal.efi)", "type": "efi", "path": abl}

def set_boot(text: str, key: str, literal: str) -> str:
    lines = text.splitlines(keepends=True)
    start = next(i for i, line in enumerate(lines) if line.split("#")[0].strip() == "[boot]")
    end = next((i for i in range(start + 1, len(lines)) if lines[i].lstrip().startswith("[")), len(lines))
    for i in range(start + 1, end):
        m = re.match(rf"^(\s*{re.escape(key)}\s*=\s*)[^#\n]*?(\s*(#[^\n]*)?\n?)$", lines[i])
        if m:
            lines[i] = m.group(1) + literal + m.group(2)
            return "".join(lines)
    lines.insert(start + 1, f"{key} = {literal}\n")
    return "".join(lines)

have = [e for e in entries if e.get("id") == android]
if have and have[0] != entry:
    sys.exit(f"unixnu.toml already has a different entry {android!r}")
if not have:
    text = text.rstrip("\n") + "\n\n" + "".join(f'[[entry]]\nid = "{android}"\ntitle = "{entry["title"]}"\n'
                                                f'type = "efi"\npath = "{abl}"\n')
    entries.append(entry)
    want["entry"] = entries
if mode == "trip":
    changes = {"default": android, "fallback": android}
elif mode == "safety":
    if boot.get("default") != "macos-next":
        sys.exit("the staged unixnu.toml does not start macos-next")
    # Without it UniXNU never reads the Boot Guard cell (BootGuard.c BgProbeSpmi): no fallback to Android, no time limit.
    if not boot.get("boot_guard_platform"):
        sys.exit("unixnu.toml has no boot_guard_platform in [boot]: Boot Guard is off and could not start Android")
    changes = {"fallback": android, "max_failures": 2}
else:
    sys.exit(f"unknown mode {mode}")
for key, value in changes.items():
    text = set_boot(text, key, f'"{value}"' if isinstance(value, str) else str(value))
    boot[key] = value
if tomllib.loads(text) != want:
    sys.exit("unixnu.toml could not be changed without changing other settings")
open(sys.argv[5], "w", encoding="utf-8").write(text)
PY
}

# --- commands --------------------------------------------------------------------------------------------------------

verify_root_image() {   # verify_root_image <build> <img>: once per file version
  local stamp
  stamp="$WORK/verified-$1-$(stat -f '%z-%m' "$2")"
  [ -e "$stamp" ] && return 0
  say "完整校验 $2（macOS $1）"
  OPD_OS_BUILD=$1 python3 "$ROOT/scripts/build_shngroot.py" --verify "$2" 2>&1 | tee -a "$WORK/upgrade.log" \
    | grep 'ALL 6 ENTRIES MATCH' >/dev/null || die "$2 不是完好的 macOS $1 系统盘映像"
  touch "$stamp"
}

stage_next() {   # the Next payloads and the unixnu.toml for the first start of 27.3.1, from unixnu.toml.orig
  local keys drops=() k out=$WORK/esp-stage/next log=$WORK/prepare.log
  keys=$(toml_tool keys "$WORK/unixnu.toml.orig") || die "unixnu.toml.orig 的默认启动项读不出来"
  say "原来的默认启动项：${keys%% *}"
  for k in disable-watchdogd; do
    if [[ " $keys " == *" $k "* ]]; then drops+=(--drop-arg "$k"); fi
  done
  rm -rf "$out"
  run_prepare() {
    OPD_OS_BUILD=$NEW_BUILD python3 "$ROOT/scripts/prepare_esp_upgrade.py" "$BOOT_IMG" --slot next \
      --os-change first-boot --os-label "$OS_LABEL" --existing-toml "$WORK/unixnu.toml.orig" --out "$out" "$@" >"$log" 2>&1
  }
  if ! run_prepare ${drops[@]+"${drops[@]}"}; then
    grep -q 'NativeMetal GPU driver' "$log" || { cat "$log" >&2; die "prepare_esp_upgrade.py 停止"; }
    say "新镜像没有 NMAdrenoMetal.bundle：首次启动去掉 agx-nmone、agx-nmv2，改用镜像自带的显卡驱动"
    drops+=(--drop-arg agx-nmone --drop-arg agx-nmv2)
    run_prepare "${drops[@]}" || { cat "$log" >&2; die "prepare_esp_upgrade.py 停止"; }
  fi
  cat "$log" >&2
  toml_tool safety "$out/unixnu.toml" "$out/unixnu.toml.safe" || die "不能给 unixnu.toml 加 Android 退路"
  mv -f "$out/unixnu.toml.safe" "$out/unixnu.toml"
  say "已备好 Next：$out（unixnu.toml 的 fallback 是 $ANDROID_ID，max_failures = 2）"
}

cmd_preflight() {
  local k dev build
  for k in OPD_NEW_ROOT_IMG OPD_OLD_ROOT_IMG OPD_ABL_EFI OPD_ABL_SHA256; do need "$k"; done
  for k in adb mcopy mdir perl ping6 python3 shasum; do command -v "$k" >/dev/null || die "缺少命令 $k"; done
  [ -f "$BOOT_IMG" ] || die "没有启动镜像 $BOOT_IMG"
  if [ -n "${OPD_BOOT_SHA256:-}" ]; then
    [ "$(shasum -a 256 "$BOOT_IMG" | awk '{print $1}')" = "$OPD_BOOT_SHA256" ] || die "$BOOT_IMG 的 SHA-256 不是 OPD_BOOT_SHA256"
  fi
  [ "$(shasum -a 256 "$OPD_ABL_EFI" | awk '{print $1}')" = "$OPD_ABL_SHA256" ] || die "$OPD_ABL_EFI 的 SHA-256 不是 OPD_ABL_SHA256"
  verify_root_image "$NEW_BUILD" "$OPD_NEW_ROOT_IMG"
  verify_root_image "$OLD_BUILD" "$OPD_OLD_ROOT_IMG"

  serial_cmd 'bootguard status' >/dev/null || die "串口 $PAD_SERIAL 没有应答：平板要在 macOS 里并插着线"
  build=$(pad "sw_vers -buildVersion" | tr -d '\r') || die "ssh 连不上平板"
  [ "$build" = "$OLD_BUILD" ] || die "平板现在是 macOS $build，不是 $OLD_BUILD"
  pad "sudo -n true" || die "平板上 sudo 需要密码"
  dev=$(esp_dev); [ -n "$dev" ] || die "平板上找不到 unixnu_esp"
  say "平板 macOS $build，unixnu_esp 是 /dev/$dev；$(pad 'sysctl -n kern.opd2515.boot_guard' | tr -d '\r')"

  mkdir -p "$WORK/esp-backup"
  if [ ! -e "$WORK/unixnu.toml.orig" ]; then
    esp_read "$dev" "$WORK/esp-backup/before-os-change.macos.img"
    esp_file "$WORK/esp-backup/before-os-change.macos.img" unixnu.toml "$WORK/unixnu.toml.orig"
    say "已备份 unixnu_esp（从 macOS 读）和 unixnu.toml.orig"
  else
    say "沿用已有的 $WORK/unixnu.toml.orig"
  fi
  stage_next
}

cmd_to_android() {
  local dev now
  [ -e "$WORK/esp-stage/next/unixnu.toml" ] || die "先运行 preflight"
  need OPD_ABL_EFI; need OPD_ABL_SHA256
  [ "$(shasum -a 256 "$OPD_ABL_EFI" | awk '{print $1}')" = "$OPD_ABL_SHA256" ] || die "$OPD_ABL_EFI 的 SHA-256 不对"
  dev=$(esp_dev); [ -n "$dev" ] || die "平板上找不到 unixnu_esp"
  mkdir -p "$WORK/trip"

  # Read-only comparison first: the trip menu is built from what is on the tablet now.
  # unixnu.toml.now is the menu undo-trip puts back, so it is never a menu that already starts Android.
  esp_read "$dev" "$WORK/trip/esp-now.img"
  esp_file "$WORK/trip/esp-now.img" unixnu.toml "$WORK/trip/unixnu.toml.tablet"
  if [ "$(toml_tool default "$WORK/trip/unixnu.toml.tablet")" = "$ANDROID_ID" ]; then
    [ -e "$WORK/trip/unixnu.toml.now" ] || die "平板的 unixnu.toml 已经默认启动 $ANDROID_ID，又没有之前保存的 unixnu.toml.now"
    say "平板的 unixnu.toml 已经默认启动 $ANDROID_ID：沿用之前保存的 unixnu.toml.now"
  else
    mv -f "$WORK/trip/unixnu.toml.tablet" "$WORK/trip/unixnu.toml.now"
  fi
  toml_tool trip "$WORK/trip/unixnu.toml.now" "$WORK/trip/unixnu.toml" || die "不能生成去 Android 的 unixnu.toml"
  diff -u "$WORK/trip/unixnu.toml.now" "$WORK/trip/unixnu.toml" >&2 || true
  [ "$(mdir -b -i "$WORK/trip/esp-now.img" ::/EFI/UniXNU/Payloads | grep -c macho)" -ge 2 ] \
    || die "unixnu_esp 上没有内核文件，不像平板的启动分区"

  # A tripped Boot Guard would start the fallback instead of 27.3.1 later on: clear it while macOS can.
  serial_cmd 'bootguard reset' >>"$WORK/upgrade.log" || true
  serial_cmd 'bootguard status' | tr -d '\r' | tee -a "$WORK/upgrade.log" | grep 'state=empty' >/dev/null \
    || die "Boot Guard 没有清掉（串口 bootguard status 不是 state=empty）"
  say "Boot Guard 已清空"

  esp_put "$dev" "$OPD_ABL_EFI" "$ABL_REL" "$WORK/trip/unixnu.toml" unixnu.toml | tee -a "$WORK/upgrade.log" \
    | grep ESP_WRITE_OK >/dev/null || { say "写入失败，放回原来的 unixnu.toml"; esp_put "$dev" "$WORK/trip/unixnu.toml.now" unixnu.toml; die "unixnu_esp 没有改成"; }
  esp_read "$dev" "$WORK/trip/esp-after.img"
  esp_file "$WORK/trip/esp-after.img" unixnu.toml "$WORK/trip/unixnu.toml.readback"
  esp_file "$WORK/trip/esp-after.img" "$ABL_REL" "$WORK/trip/abl.readback"
  if ! cmp -s "$WORK/trip/unixnu.toml" "$WORK/trip/unixnu.toml.readback" || ! cmp -s "$OPD_ABL_EFI" "$WORK/trip/abl.readback"; then
    esp_put "$dev" "$WORK/trip/unixnu.toml.now" unixnu.toml
    die "回读和写入的不同，已放回原来的 unixnu.toml"
  fi
  say "unixnu_esp 回读一致；重启进 Android（UniXNU 默认项 $ANDROID_ID）"

  pad "sudo -n shutdown -r now" || true
  now=$SECONDS
  if ! wait_adb 600; then
    say "10 分钟内没有等到 Android 的 root ADB。平板可能停在 UniXNU 菜单：用音量键选 macOS 27.3 的 Stable 或 Next 进 macOS。"
    say "黑屏不动时长按电源键 10 秒重启：UniXNU 仍默认启动 $ANDROID_ID，要在它 3 秒倒计时内按音量键，再选 Stable 或 Next。"
    say "进了 macOS 后运行：$0 undo-trip（放回 $WORK/trip/unixnu.toml.now）"
    exit 1
  fi
  say "Android 已就绪（$((SECONDS - now)) 秒），root ADB 可用"
}

cmd_undo_trip() {   # from macOS: the menu as it was before to-android
  local dev
  [ -e "$WORK/trip/unixnu.toml.now" ] || die "没有 $WORK/trip/unixnu.toml.now"
  dev=$(esp_dev); [ -n "$dev" ] || die "平板上找不到 unixnu_esp"
  esp_put "$dev" "$WORK/trip/unixnu.toml.now" unixnu.toml | grep ESP_WRITE_OK >/dev/null || die "没有写成"
  say "已放回原来的 unixnu.toml"
}

android_install_esp() {   # android_install_esp <stage dir>: payloads and unixnu.toml, compared before writing
  local src=$1
  cat > "$src/install.sh" <<EOF
set -e
SRC=/data/local/tmp/opd_next; MNT=/data/local/tmp/esp_mnt; DST=\$MNT/EFI/UniXNU
mkdir -p \$MNT
mount -t vfat -o ro /dev/block/by-name/unixnu_esp \$MNT
trap 'cd /; umount \$MNT' EXIT
echo "$OPD_ABL_SHA256  \$DST/$ABL_REL" | sha256sum -c - >/dev/null || { echo "ABL_MISSING"; exit 1; }
same() { (cd \$DST/Payloads && grep -v "^#" \$SRC/Payloads/SHA256SUMS-next.txt | sha256sum -c - >/dev/null 2>&1) \
         && cmp -s \$SRC/unixnu.toml \$DST/unixnu.toml; }
if same; then echo NEXT_SLOT_ALREADY; exit 0; fi
mount -o remount,rw \$MNT
for f in "" .adt .vroot .trustcache .gpuaddon; do
  need=\$(stat -c %s \$SRC/Payloads/kernel-next.macho\$f)
  free=\$((\$(df -k \$MNT | tail -1 | awk '{print \$4}') * 1024))
  [ \$free -gt \$((need + 4194304)) ] || { echo "NO_SPACE kernel-next.macho\$f needs \$need, free \$free"; exit 1; }
  cp \$SRC/Payloads/kernel-next.macho\$f \$DST/Payloads/kernel-next.macho\$f.tmp
  mv -f \$DST/Payloads/kernel-next.macho\$f.tmp \$DST/Payloads/kernel-next.macho\$f
done
cp \$SRC/unixnu.toml \$DST/unixnu.toml.tmp
mv -f \$DST/unixnu.toml.tmp \$DST/unixnu.toml
sync
echo 3 > /proc/sys/vm/drop_caches
same || { echo "READBACK_DIFFERS"; exit 1; }
echo NEXT_SLOT_OK
EOF
  adb shell 'rm -rf /data/local/tmp/opd_next && mkdir -p /data/local/tmp/opd_next' >/dev/null
  adb push "$src/Payloads" "$src/unixnu.toml" "$src/install.sh" /data/local/tmp/opd_next/ >/dev/null
  adb_root 'sh /data/local/tmp/opd_next/install.sh' | tee -a "$WORK/upgrade.log" | grep -E 'NEXT_SLOT_(OK|ALREADY)' >/dev/null
}

android_put_toml() {   # android_put_toml <file>: unixnu.toml only, compared before writing
  adb push "$1" /data/local/tmp/opd_unixnu.toml >/dev/null
  adb_root 'set -e; M=/data/local/tmp/esp_mnt; mkdir -p $M; mount -t vfat -o rw /dev/block/by-name/unixnu_esp $M;
            trap "cd /; umount $M" EXIT; D=$M/EFI/UniXNU;
            if ! cmp -s /data/local/tmp/opd_unixnu.toml $D/unixnu.toml; then
              cp /data/local/tmp/opd_unixnu.toml $D/unixnu.toml.tmp; mv -f $D/unixnu.toml.tmp $D/unixnu.toml; sync;
              echo 3 > /proc/sys/vm/drop_caches; fi;
            cmp /data/local/tmp/opd_unixnu.toml $D/unixnu.toml && echo TOML_OK' | grep TOML_OK >/dev/null
}

root_disk_state() {    # root_disk_state <img> -> same | different (anything else stops)
  local out
  if out=$(python3 "$ROOT/scripts/android_partition.py" image-write "$1" --partition unixnu 2>&1); then
    echo "$out" >> "$WORK/upgrade.log"; echo same
  elif grep -q '不同：' <<<"$out"; then
    echo "$out" >> "$WORK/upgrade.log"; echo different
  else
    echo "$out" >&2; die "比较系统盘时出错"
  fi
}

write_root_disk() {    # write_root_disk <img>
  local bytes
  bytes=$(adb_root 'blockdev --getsize64 /dev/block/by-name/unixnu')
  [[ "$bytes" =~ ^[0-9]+$ ]] || die "读不出 unixnu 的容量"
  python3 "$ROOT/scripts/android_partition.py" image-write "$1" --partition unixnu \
    --write --confirm-partition unixnu --confirm-bytes "$bytes" 2>&1 | tee -a "$WORK/upgrade.log" | grep '写入完成' >/dev/null \
    || die "系统盘没有写完：重新运行同一条命令，不要启动 macOS"
}

cmd_android() {
  need OPD_NEW_ROOT_IMG; need OPD_OLD_ROOT_IMG; need OPD_ABL_SHA256
  wait_adb 30 || die "没有可用的 root ADB：平板要在 Android 里"
  local now="$WORK/esp-backup/android-before-write.img"

  # Backup of unixnu_esp as Android sees it, then check that it is the menu to-android wrote.
  if [ ! -e "$now" ]; then
    python3 "$ROOT/scripts/android_partition.py" image-read --partition unixnu_esp --out "$now.part" | tee -a "$WORK/upgrade.log"
    mv -f "$now.part" "$now"
  fi
  esp_file "$now" unixnu.toml "$WORK/trip/unixnu.toml.android"
  cmp -s "$WORK/trip/unixnu.toml.android" "$WORK/trip/unixnu.toml" \
    || cmp -s "$WORK/trip/unixnu.toml.android" "$WORK/esp-stage/next/unixnu.toml" \
    || die "unixnu_esp 上的 unixnu.toml 既不是去 Android 用的，也不是新的"

  local new_root old_root
  new_root=$(root_disk_state "$OPD_NEW_ROOT_IMG")
  if [ "$new_root" = same ]; then
    say "系统盘已经是 $NEW_BUILD"
  else
    old_root=$(root_disk_state "$OPD_OLD_ROOT_IMG")
    [ "$old_root" = same ] || [ "${OPD_ALLOW_ROOT_MISMATCH:-0}" = 1 ] \
      || die "平板的系统盘与 $OPD_OLD_ROOT_IMG 不同：回退时写回的不是原来的系统盘（确定要继续就设 OPD_ALLOW_ROOT_MISMATCH=1）"
    say "回退用的 $OLD_BUILD 映像与平板现在的系统盘一致"
  fi

  android_install_esp "$WORK/esp-stage/next" || die "Next 没有写成：重新运行 android；还没写系统盘，旧系统仍能启动"
  say "Next 内核与 unixnu.toml 已写入并回读一致"

  if [ "$new_root" = different ]; then
    say "写入 $NEW_BUILD 系统盘；从这里开始 $OLD_BUILD 不能启动"
    write_root_disk "$OPD_NEW_ROOT_IMG"
  fi
  say "系统盘是 $NEW_BUILD；重启进 macOS $OS_LABEL"
  adb reboot
  wait_adb_gone
  cmd_verify
}

cmd_verify() {   # 27.3.1 confirmed by Boot Guard, or the fallback to Android noticed
  local build="" state="" end=$((SECONDS + 1800))
  say "等 macOS 启动：首次启动最长 10 分钟；两次没有起来时 UniXNU 会自己进 Android"
  while :; do
    if [ "$(adb get-state 2>/dev/null)" = device ]; then
      die "平板进了 Android（Boot Guard 判定 $NEW_BUILD 两次没有起来）。回到 $OLD_BUILD：$0 rollback"
    fi
    if [ -e "$PAD_SERIAL" ] && build=$(PAD_TIMEOUT=30 pad "sw_vers -buildVersion" 2>/dev/null | tr -d '\r') \
       && state=$(PAD_TIMEOUT=30 pad 'sysctl -n kern.opd2515.boot_guard' 2>/dev/null | tr -d '\r'); then
      [ "$build" = "$NEW_BUILD" ] || die "平板启动的是 macOS $build"
      if grep -E 'confirmed=1|pending=0 .*wdog=0 .*ws_pid=[1-9]' <<<"$state" >/dev/null; then
        break
      fi
    fi
    [ $SECONDS -lt $end ] || die "30 分钟内没有等到确认（最后的 Boot Guard：${state:-无}）。长按电源键 10 秒断电再开机：再失败一次 UniXNU 就进 Android"
    sleep 15
  done
  say "macOS $OS_LABEL 已启动（$build），Boot Guard：$state"
  say "启动参数：$(pad 'sysctl -n kern.bootargs' | tr -d '\r')"
}

cmd_rollback() {
  need OPD_OLD_ROOT_IMG
  local esp="$WORK/esp-backup/android-before-write.img" bytes old_root
  wait_adb 30 || die "没有可用的 root ADB：平板要在 Android 里"
  [ -e "$esp" ] && [ -e "$WORK/unixnu.toml.orig" ] || die "没有 $esp 或 unixnu.toml.orig"
  old_root=$(root_disk_state "$OPD_OLD_ROOT_IMG")
  if [ "$old_root" = different ]; then
    write_root_disk "$OPD_OLD_ROOT_IMG"
  fi
  bytes=$(adb_root 'blockdev --getsize64 /dev/block/by-name/unixnu_esp')
  if ! python3 "$ROOT/scripts/android_partition.py" image-write "$esp" --partition unixnu_esp >>"$WORK/upgrade.log" 2>&1; then
    python3 "$ROOT/scripts/android_partition.py" image-write "$esp" --partition unixnu_esp \
      --write --confirm-partition unixnu_esp --confirm-bytes "$bytes" 2>&1 | tee -a "$WORK/upgrade.log" | grep '写入完成' >/dev/null \
      || die "unixnu_esp 没有写完：重新运行 rollback"
  fi
  android_put_toml "$WORK/unixnu.toml.orig" || die "unixnu.toml.orig 没有写成：重新运行 rollback"
  say "系统盘、启动分区和 unixnu.toml 都已回到 $OLD_BUILD；重启"
  adb reboot
  wait_adb_gone
  wait_serial 900 || die "15 分钟内串口没有应答"
  # After two failed starts the cell says tripped, and UniXNU would keep starting the fallback instead of the old default.
  serial_cmd 'bootguard reset' >>"$WORK/upgrade.log" || true
  say "macOS 已启动：$(pad 'sw_vers -buildVersion' 2>/dev/null | tr -d '\r')；$(serial_cmd 'bootguard status' | tr -d '\r' | grep -o 'state=[a-z]*' | head -1)"
}

case "${1:-}" in
  preflight)  cmd_preflight ;;
  to-android) cmd_to_android ;;
  undo-trip)  cmd_undo_trip ;;
  android)    cmd_android ;;
  verify)     cmd_verify ;;
  rollback)   cmd_rollback ;;
  all)        cmd_preflight; cmd_to_android; cmd_android ;;
  *)          sed -n '3,34p' "$0"; exit 2 ;;
esac
