#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adds the 2.5x and 2.625x HiDPI modes of the OPPO Pad Mini panel, or removes them again. Runs on the tablet.
#
#   sudo bash install-opd-display-override.sh              add the modes
#   sudo bash install-opd-display-override.sh --uninstall  put back what was there before
#        bash install-opd-display-override.sh --status     show what is installed
#
# The modes are one property list in /Library/Displays on the Data volume. The sealed system volume is not touched, and no
# scale is selected: the display stays at the scale in use. macOS reads the list when the display connects, so a change
# shows after a restart. The kernel must allow scaled modes (RGBLayer_MaxScale=2); with another kernel the list has no effect.
#
# OPD_OVERRIDE_ROOT puts every path under another folder and needs no root. The tests use it.

set -euo pipefail

SRC="$(cd "$(dirname "$0")" && pwd)/DisplayVendorID-610/DisplayProductID-756e6b6e"
ROOT="${OPD_OVERRIDE_ROOT:-}"
DIR="${ROOT}/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610"
DST="${DIR}/DisplayProductID-756e6b6e"
BACKUP_DIR="${ROOT}/Library/Application Support/org.unixnu.opd-display-override"
BACKUP="${BACKUP_DIR}/DisplayProductID-756e6b6e.before"
# A copy of the file this script installed. It tells an older version of the script's file from a file of another program.
RECORD="${BACKUP_DIR}/DisplayProductID-756e6b6e.installed"
SCALE_BIN="${SCALE_BIN:-/Users/macos/bin/opd-display-scale}"

# WindowServer runs as another user and has to read the folders.
umask 022

die() { echo "错误：$*" >&2; exit 1; }

usage() { sed -n '3,7p' "$0" | cut -c3-; }

need_root() {
    [ -n "$ROOT" ] || [ "$(id -u)" -eq 0 ] || die "需要管理员权限，请在命令前加 sudo。"
}

same() { [ -f "$1" ] && [ -f "$2" ] && cmp -s "$1" "$2"; }

# Removes unfinished copies, also those of a run that lost power, and the folders that are empty,
# from the innermost to /Library/Displays.
clean_up() {
    rm -f "${DIR:?}/.opd-override."* "${BACKUP_DIR:?}/.opd-override."*
    rmdir "${BACKUP_DIR:?}" 2>/dev/null || true
    local d="$DIR"
    while [ "$d" != "${ROOT}/Library" ]; do
        [ ! -d "$d" ] || rmdir "${d:?}" 2>/dev/null || break
        d="$(dirname "$d")"
    done
}

# Writes $1 to $2 through a temporary file in the same folder, so $2 is either the old file or the complete new one,
# also after a power loss.
put_file() {
    local tmp
    mkdir -p "$(dirname "$2")" || die "无法创建文件夹 $(dirname "$2")。"
    tmp="$(mktemp "$(dirname "$2")/.opd-override.XXXXXX")" || die "无法写入 $(dirname "$2")。"
    if ! { cp "$1" "$tmp" && cmp -s "$1" "$tmp" && chmod 0644 "$tmp" && { [ -n "$ROOT" ] || chown root:wheel "$tmp"; } &&
        sync && mv -f "$tmp" "$2" && sync; }; then
        die "写入 $2 失败，原文件没有改动。"
    fi
}

# Every step leaves a state that both a new installation and --uninstall accept.
install_override() {
    [ -f "$SRC" ] || die "找不到显示缩放配置：$SRC"
    plutil -lint -s "$SRC" || die "显示缩放配置格式不对：$SRC"
    if same "$SRC" "$DST"; then
        same "$SRC" "$RECORD" || put_file "$SRC" "$RECORD"
        echo "已经安装过，没有改动。"
        return
    fi
    # A backup that exists holds the file from before the first installation and stays.
    if [ -f "$DST" ] && [ ! -f "$BACKUP" ] && ! same "$DST" "$RECORD"; then
        put_file "$DST" "$BACKUP"
        echo "原有的配置已备份到 $BACKUP"
    fi
    put_file "$SRC" "$DST"
    put_file "$SRC" "$RECORD"
    echo "已安装 2.5× 和 2.625× 显示模式，当前倍率没有改变。"
    echo "重启平板后，在「系统设置 → 显示器」或控制中心的「显示与传感器」里选择倍率。"
}

# Selects 2x for the user at the screen. Without it macOS chooses a mode itself once the scaled ones are gone.
select_2x() {
    local uid
    [ -z "$ROOT" ] || return 0
    uid="$(stat -f %u /dev/console)"
    if [ -x "$SCALE_BIN" ] && [ "$uid" -ge 500 ] &&
        launchctl asuser "$uid" sudo -u "#$uid" "$SCALE_BIN" 2.0 --persist >/dev/null 2>&1; then
        echo "已切回 2.0×。"
    else
        echo "提示：如果正在用 2.5× 或 2.625×，请在重启前到「系统设置 → 显示器」选回 2.0×（840 × 1260）。"
    fi
}

uninstall_override() {
    # Without a backup and a record, any other file is not from this script and stays, also with --force.
    if [ ! -f "$BACKUP" ] && [ ! -f "$RECORD" ] && ! same "$DST" "$SRC"; then
        echo "没有安装，不需要卸载。"
        return
    fi
    if [ -f "$DST" ] && [ "$FORCE" -eq 0 ] && ! same "$DST" "$SRC" && ! same "$DST" "$RECORD" && ! same "$DST" "$BACKUP"; then
        die "$DST 和本脚本安装的内容不同，没有删除。确认不需要后加 --force 再执行。"
    fi
    select_2x
    if [ -f "$BACKUP" ]; then
        same "$BACKUP" "$DST" || put_file "$BACKUP" "$DST"
        # The backup goes last: with it, a run that stopped here can be repeated.
        rm -f "${RECORD:?}"
        rm -f "${BACKUP:?}"
        echo "已恢复安装前的配置。"
    else
        rm -f "${DST:?}"
        rm -f "${RECORD:?}"
        echo "已删除 2.5× 和 2.625× 显示模式。"
    fi
    echo "重启平板后生效。"
}

show_status() {
    if [ ! -f "$DST" ]; then
        echo "未安装"
    elif same "$SRC" "$DST"; then
        echo "已安装"
    elif same "$RECORD" "$DST"; then
        echo "已安装，但和本脚本带的配置版本不同。重新执行安装可以更新。"
    else
        echo "已有其他配置：$DST"
    fi
    [ ! -f "$BACKUP" ] || echo "安装前的配置备份：$BACKUP"
}

ACTION=install
FORCE=0
for arg in "$@"; do
    case "$arg" in
        --uninstall) ACTION=uninstall ;;
        --status) ACTION=status ;;
        --force) FORCE=1 ;;
        -h | --help) usage; exit 0 ;;
        *) usage >&2; die "不认识的参数：$arg" ;;
    esac
done

if [ "$ACTION" != status ]; then
    need_root
    trap 'exit 130' INT TERM HUP
    trap clean_up EXIT
fi

case "$ACTION" in
    install) install_override ;;
    uninstall) uninstall_override ;;
    status) show_status ;;
esac
