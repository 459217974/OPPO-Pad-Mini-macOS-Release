#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Gives the main account of the tablet its account credential (docs/ACCOUNT_CREDENTIALS.md, section 8).
#
#   aks-main-enable.sh STEP          prints what the step does and changes nothing
#   sudo aks-main-enable.sh STEP --run
#
# opendirectoryd gives the first credential on a volume to the next admin that logs in with a password, and gives none
# by itself while another account has one. The test account fvtest of aks-fv-check.sh holds the only one, tagged with
# ;DisabledTags;SecureToken, and its password is not used. So fvtest is deleted, the login record it leaves is purged,
# the tag of the main account is removed, and after a restart the main account becomes the first credential account at
# its next password login, automatic login included.
#
# The script never reads, stores or passes a password. Boot arguments, automatic login and /etc/kcpassword are never
# written, the password hash of the main account is never touched, and the script does not restart the tablet.
set -u

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=aks-fv-check.sh
. "$HERE/aks-fv-check.sh"

FV_STATE=$STATE
MAIN_STATE=/private/var/root/opd-aks-main
DSLOCAL_USERS=/private/var/db/dslocal/nodes/Default/users
MAIN_STEPS="preflight backup retire-fvtest untag-main confirm-main finish restore-fvtest restore-main"

# ---- Pure functions (tests/test_aks_main_enable.py) ----

# pick_main_user AUTOLOGIN EXISTS UID501: the account opd-unlockd treats as the main one. The auto-login account when it
# exists (yes/no), otherwise the account with uid 501.
pick_main_user() {
    if [ -n "$1" ] && [ "$2" = yes ]; then echo "$1"; else echo "$3"; fi
}

# next_step KERNEL FV COUNT FVREC MAIN MAINTAG MAINREC
#   KERNEL  yes when kern.opd2515_aks_fv is 1
#   FV      absent, or credential_state of fvtest (none, disabled, active)
#   COUNT   login records on the data volume
#   FVREC   yes when one of them belongs to fvtest (alive or saved by retire-fvtest)
#   MAIN    credential_state of the main account; MAINTAG yes when it has the tag; MAINREC yes when it has a record
next_step() {
    [ "$1" = yes ] || { echo kernel; return; }
    case $5 in
        active) if [ "$7" != yes ]; then echo broken; elif [ "$2" = absent ]; then echo done; else echo finish; fi; return ;;
        disabled) if [ "$7" = yes ]; then echo untag-main; else echo broken; fi; return ;;
    esac
    [ "$7" = no ] || { echo broken; return; }
    case $2 in
        active) echo tag-fvtest ;;
        disabled|none)
            if [ "$3" = 0 ] || { [ "$3" = 1 ] && [ "$4" = yes ]; }; then echo retire-fvtest; else echo blocked; fi ;;
        absent)
            if [ "$3" = 0 ]; then
                if [ "$6" = yes ]; then echo untag-main; else echo login; fi
            elif [ "$3" = 1 ] && [ "$4" = yes ]; then echo retire-fvtest
            else echo blocked
            fi ;;
        *) echo blocked ;;
    esac
}

explain_next() {
    case $1 in
        kernel) echo "内核不提供账户凭据：装上默认打开凭据的内核，或去掉启动参数里的 aks-fv=0，重启后再来。" ;;
        retire-fvtest) echo "下一步：backup，然后 retire-fvtest。" ;;
        tag-fvtest) echo "fvtest 的凭据生效着，opendirectoryd 不会删除最后一个凭据账户。先补标记：sudo dscl . -append /Users/fvtest AuthenticationAuthority '$TAG'" ;;
        untag-main) echo "下一步：untag-main，然后重启。" ;;
        login) echo "主账户已去掉标记、卷上没有记录：重启平板，自动登录会让它取得凭据；停在登录界面时输一次登录密码。然后运行 confirm-main。" ;;
        finish) echo "主账户已有凭据。下一步：finish，清理 fvtest 的剩余文件。" ;;
        done) echo "主账户已有凭据，fvtest 已删除，没有剩下要做的。" ;;
        broken) echo "主账户的 AuthenticationAuthority 和卷上的记录对不上，不自动处理。运行 restore-main 补回标记后再查。" ;;
        *) echo "卷上的登录记录不止 fvtest 一个，或属于别的账户，不自动处理。" ;;
    esac
}

# ---- What the tablet says ----

main_user() {
    local auto exists=no
    auto=$(defaults read /Library/Preferences/com.apple.loginwindow autoLoginUser 2>/dev/null)
    [ -n "$auto" ] && user_exists "$auto" && exists=yes
    pick_main_user "$auto" "$exists" "$(dscl . -search /Users UniqueID 501 2>/dev/null | awk 'NR == 1 {print $1}')"
}
is_admin() { dseditgroup -o checkmember -m "$1" admin >/dev/null 2>&1; }
saved_fv_uuid() { cat "$MAIN_STATE/fvtest.uuid" 2>/dev/null; }

# Sets MAIN, MAIN_UUID, MAIN_AUTH, FV_STATE_NOW, FV_UUID, NEXT and the volume record variables.
read_state() {
    local kernel=no fvrec=no mainrec=no maintag=no
    MAIN=$(main_user)
    [ -n "$MAIN" ] && user_exists "$MAIN" || stop "找不到主账户。"
    MAIN_UUID=$(user_uuid "$MAIN")
    [ -n "$MAIN_UUID" ] || stop "读不到 $MAIN 的 UUID。"
    MAIN_AUTH=$(authority "$MAIN")
    [ -n "$MAIN_AUTH" ] || stop "读不到 $MAIN 的 AuthenticationAuthority。"
    has_hash "$MAIN_AUTH" || stop "$MAIN 没有密码哈希，不处理。"
    has_tag "$MAIN_AUTH" && maintag=yes
    if user_exists "$TEST_USER"; then
        FV_STATE_NOW=$(credential_state "$(authority "$TEST_USER")")
        FV_UUID=$(user_uuid "$TEST_USER")
    else
        FV_STATE_NOW=absent
        FV_UUID=$(saved_fv_uuid)
    fi
    read_volume_records
    [ -n "$FV_UUID" ] && volume_record "$FV_UUID" && fvrec=yes
    volume_record "$MAIN_UUID" && mainrec=yes
    provided && kernel=yes
    NEXT=$(next_step "$kernel" "$FV_STATE_NOW" "$VOLUME_COUNT" "$fvrec" "$(credential_state "$MAIN_AUTH")" "$maintag" "$mainrec")
}

# Other admins without the tag could take the first credential before the main account does.
check_other_admins() {
    local user
    for user in $(dscl . -list /Users UniqueID | awk '$2 >= 500 {print $1}'); do
        [ "$user" = "$MAIN" ] || [ "$user" = "$TEST_USER" ] && continue
        is_admin "$user" || continue
        could_gain_credential "$(authority "$user")" && stop "管理员 $user 没有 ${TAG}，它可能先取得第一个凭据。"
    done
    ok "除主账户外，没有会取得第一个凭据的管理员"
}

need_main_backup() { [ -f "$MAIN_STATE/backup.ok" ] || stop "还没有备份，先运行 backup。"; ok "备份在 $(cat "$MAIN_STATE/backup.ok")"; }
need_main_plain() {
    [ "$(credential_state "$MAIN_AUTH")" = none ] || stop "$MAIN 已经有 SecureToken 记号，不是这一步要处理的状态。"
    is_admin "$MAIN" || stop "$MAIN 不是管理员，不会自动取得第一个凭据。"
}

# opendirectoryd deletes the login records whose account no longer exists. The answer is printed as it is; it holds no
# secret. The call needs root and a kernel that provides the credentials.
purge_orphans() {
    /usr/bin/osascript -l JavaScript - <<'JS'
ObjC.import('OpenDirectory');
var error = $();
var node = $.ODNode.nodeWithSessionTypeError($.ODSession.defaultSession, $.kODNodeTypeLocalNodes, error);
if (!node || node.isNil()) {
    'local node: ' + (error.isNil() ? 'nil' : ObjC.unwrap(error.localizedDescription));
} else {
    var failed = $();
    node.customFunctionPayloadError('SecureTokenPurgeOrphaned', $.NSDictionary.dictionary, failed);
    failed.isNil() ? 'SecureTokenPurgeOrphaned: ok' :
        'SecureTokenPurgeOrphaned: error ' + failed.code + ' ' + ObjC.unwrap(failed.localizedDescription);
}
JS
}

# ---- Steps ----

explain_preflight() { echo "只读检查：系统、启动参数、内核是否提供凭据、opd-unlockd、主账户和 fvtest 的状态、数据卷上的登录记录，并说明下一步。"; }
step_preflight() {
    check_system; check_unlockd
    read_state
    say "  主账户 ${MAIN}（${MAIN_UUID}）：$(credential_state "$MAIN_AUTH")，$(has_tag "$MAIN_AUTH" && echo 带标记 || echo 没有标记)"
    say "  fvtest：${FV_STATE_NOW}"
    say "  数据卷上的登录记录：$VOLUME_COUNT 条"
    check_other_admins
    say "  $(explain_next "$NEXT")"
}

explain_backup() { cat <<TEXT
把 /private/var/db/dslocal、/Library/Keychains 和主账户的 ~/Library/Keychains 复制到 $MAIN_STATE/backup-<时间>，
只有 root 能读，不离开平板。不备份 /etc/kcpassword。
TEXT
}
step_backup() {
    local target need free home
    check_system
    read_state
    target="$MAIN_STATE/backup-$(date +%Y%m%d-%H%M%S)"
    mkdir "$target" || stop "不能创建 ${target}。"
    need=$(du -sk /private/var/db/dslocal /Library/Keychains | awk '{n += $1} END {print n}')
    free=$(df -k "$MAIN_STATE" | awk 'NR == 2 {print $4}')
    [ "$free" -gt $((need * 2 + 1048576)) ] || stop "可用空间不足。"
    ditto /private/var/db/dslocal "$target/dslocal" && diff -rq /private/var/db/dslocal "$target/dslocal" >/dev/null ||
        stop "dslocal 没有完整复制。经 SSH 运行时，给 SSH 打开「完全磁盘访问权限」。"
    ditto /Library/Keychains "$target/Keychains-system" || stop "系统钥匙串没有完整复制。"
    home=$(dscl . -read "/Users/$MAIN" NFSHomeDirectory | awk '{print $2}')
    if [ -d "$home/Library/Keychains" ]; then
        ditto "$home/Library/Keychains" "$target/Keychains-$MAIN" || stop "$MAIN 的钥匙串没有完整复制。"
    fi
    printf '%s\n' "$target" >"$MAIN_STATE/backup.ok"
    sync
    ok "备份在 $target"
}

explain_retire_fvtest() { cat <<TEXT
要求：内核提供凭据、已备份、fvtest 是 aks-fv-check.sh 建的并且带着 ${TAG}、卷上只有它的登录记录、主账户带着标记。
保存 fvtest 的账户记录、个人文件夹和管理员身份到 ${MAIN_STATE}，取消它的管理员身份，删除账户，
再让 opendirectoryd 删掉没有对应账户的登录记录。结束时卷上应没有登录记录。主账户不变。
TEXT
}
step_retire_fvtest() {
    local mark home
    check_system; check_unlockd; need_provided; need_main_backup
    read_state
    [ "$NEXT" = retire-fvtest ] || stop "$(explain_next "$NEXT")"
    has_tag "$MAIN_AUTH" || stop "$MAIN 没有标记：先运行 restore-main，免得它在中途取得凭据。"
    check_other_admins
    if [ "$FV_STATE_NOW" != absent ]; then
        mark=$(cat "$FV_STATE/mark" 2>/dev/null)
        [ -n "$mark" ] && dscl . -read "/Users/$TEST_USER" RealName | grep -qF "$mark" ||
            stop "$TEST_USER 不是 aks-fv-check.sh 建的，不动它。"
        [ -n "$FV_UUID" ] || stop "读不到 $TEST_USER 的 UUID。"
        [ ! -e "$MAIN_STATE/fvtest.plist" ] || stop "$MAIN_STATE/fvtest.plist 已经存在，不覆盖。"
        home=$(dscl . -read "/Users/$TEST_USER" NFSHomeDirectory | awk '{print $2}')
        ditto "$DSLOCAL_USERS/$TEST_USER.plist" "$MAIN_STATE/fvtest.plist" || stop "没有保存 $TEST_USER 的账户记录。"
        printf '%s\n' "$FV_UUID" >"$MAIN_STATE/fvtest.uuid"
        printf '%s\n' "$home" >"$MAIN_STATE/fvtest.home"
        if is_admin "$TEST_USER"; then echo yes; else echo no; fi >"$MAIN_STATE/fvtest.admin"
        sync
        ok "已保存 $TEST_USER 的账户记录"
        if is_admin "$TEST_USER"; then
            dseditgroup -o edit -d "$TEST_USER" -t user admin || stop "没有取消 $TEST_USER 的管理员身份。"
        fi
        if ! dscl . -delete "/Users/$TEST_USER"; then
            [ "$(cat "$MAIN_STATE/fvtest.admin")" = no ] || dseditgroup -o edit -a "$TEST_USER" -t user admin
            rm -f "${MAIN_STATE:?}/fvtest.plist" "${MAIN_STATE:?}/fvtest.uuid" "${MAIN_STATE:?}/fvtest.home" "${MAIN_STATE:?}/fvtest.admin"
            stop "opendirectoryd 拒绝删除 ${TEST_USER}，已恢复它的管理员身份，什么都没有改。"
        fi
        user_exists "$TEST_USER" && stop "$TEST_USER 仍然存在。"
        ok "$TEST_USER 已删除"
        if [ -n "$home" ] && [ -d "$home" ]; then
            mv "$home" "$MAIN_STATE/fvtest-home" || stop "没有移走 ${home}。账户已删除，运行 restore-fvtest 恢复。"
            ok "个人文件夹移到 $MAIN_STATE/fvtest-home"
        fi
    fi
    read_volume_records
    if [ "$VOLUME_COUNT" != 0 ]; then
        say "  $(purge_orphans)"
        read_volume_records
    fi
    [ "$VOLUME_COUNT" = 0 ] ||
        stop "数据卷上还有 $VOLUME_COUNT 条登录记录。主账户没有改动。运行 restore-fvtest 后重启，fvtest 会带着标记回来。"
    ok "数据卷上没有登录记录了"
}

explain_untag_main() { cat <<TEXT
要求：内核提供凭据、卷上没有登录记录、fvtest 已删除、主账户带着 ${TAG} 而没有凭据。
只去掉主账户的 ${TAG}。之后重启平板：自动登录会让主账户取得第一个凭据；开机停在登录界面时，输一次登录密码。
opendirectoryd 每次启动只尝试一次，所以这一步之后必须重启，同一次开机里输密码不起作用。
TEXT
}
step_untag_main() {
    check_system; check_unlockd; need_provided; need_main_backup
    read_state
    [ "$NEXT" = untag-main ] || stop "$(explain_next "$NEXT")"
    check_other_admins
    if [ "$(credential_state "$MAIN_AUTH")" = none ]; then need_main_plain; fi
    dscl . -delete "/Users/$MAIN" AuthenticationAuthority "$TAG" || stop "没有去掉 $MAIN 的标记。"
    has_tag "$(authority "$MAIN")" && stop "$MAIN 仍带着标记。"
    ok "$MAIN 的标记已去掉"
    boot_session >"$MAIN_STATE/untag-boot"
    say "  现在重启平板，然后运行 confirm-main。"
}

explain_confirm_main() { echo "只读检查：主账户有生效的凭据、卷上有它的登录记录，并从 opendirectoryd 的日志找授予记录。"; }
step_confirm_main() {
    local since
    check_system
    read_state
    if [ "$(cat "$MAIN_STATE/untag-boot" 2>/dev/null)" = "$(boot_session)" ]; then
        stop "去掉标记之后还没有重启。opendirectoryd 在这次开机里已经判断过「不添加」，重启后再来。"
    fi
    since=$(date -r "$(sysctl -n kern.boottime | sed -E 's/.*sec = ([0-9]+).*/\1/')" '+%Y-%m-%d %H:%M:%S')
    log show --start "$since" --style compact --info --predicate \
        'process == "opendirectoryd" AND eventMessage CONTAINS "first user SEP credential"' 2>/dev/null |
        grep -F "$MAIN_UUID" | tail -3 | sed 's/^/  日志：/'
    case $NEXT in
        finish|done) ;;
        login) stop "$MAIN 还没有取得凭据。在登录界面或终端（dscl . -authonly $MAIN）输一次登录密码，再运行这一步。" ;;
        *) stop "$(explain_next "$NEXT")" ;;
    esac
    token_enabled "$MAIN" || stop "sysadminctl 没有报告 $MAIN 的 SecureToken 为 ENABLED。"
    ok "$MAIN 取得了凭据，卷上有它的登录记录（共 $VOLUME_COUNT 条）"
}

explain_finish() { cat <<TEXT
要求：主账户的凭据生效、fvtest 已删除。删除 $MAIN_STATE 里 fvtest 的账户记录和个人文件夹，
以及 aks-fv-check.sh 为 fvtest 保存的文件（不读取其中的密码）。之后不能再用 restore-fvtest。
TEXT
}
step_finish() {
    check_system
    read_state
    [ "$NEXT" = done ] || [ "$NEXT" = finish ] || stop "$(explain_next "$NEXT")"
    [ "$FV_STATE_NOW" = absent ] || stop "$TEST_USER 还在。主账户已有凭据，可以用 aks-fv-check.sh delete 删除它。"
    rm -f "${MAIN_STATE:?}/fvtest.plist" "${MAIN_STATE:?}/fvtest.uuid" "${MAIN_STATE:?}/fvtest.home" "${MAIN_STATE:?}/fvtest.admin"
    rm -rf "${MAIN_STATE:?}/fvtest-home"
    rm -f "${FV_STATE:?}/password" "${FV_STATE:?}/password.next" "${FV_STATE:?}/wrong" "${FV_STATE:?}/old" \
        "${FV_STATE:?}/mark" "${FV_STATE:?}/boot" "${FV_STATE:?}/others" "${FV_STATE:?}/backup.ok"
    ok "fvtest 的剩余文件已删除"
    say "  备份还在 $MAIN_STATE/backup-* 和 $FV_STATE/backup-*，含密码哈希和钥匙串，不需要时自行删除。"
}

explain_restore_fvtest() { cat <<TEXT
retire-fvtest 删除了 fvtest、卷上却还留着它的登录记录时用。把保存的账户记录、个人文件夹和管理员身份放回去。
opendirectoryd 重启后才读到这个账户：运行后重启平板，fvtest 带着 ${TAG} 回来，和删除前一样。
TEXT
}
step_restore_fvtest() {
    local uuid home
    check_system
    [ -f "$MAIN_STATE/fvtest.plist" ] || stop "没有保存的 fvtest 账户记录。"
    user_exists "$TEST_USER" && stop "$TEST_USER 已经存在。"
    uuid=$(saved_fv_uuid)
    read_volume_records
    volume_record "$uuid" || stop "卷上已经没有 fvtest 的登录记录，放回账户也恢复不了它的凭据。"
    [ ! -e "$DSLOCAL_USERS/$TEST_USER.plist" ] || stop "$DSLOCAL_USERS/$TEST_USER.plist 已经存在。"
    ditto "$MAIN_STATE/fvtest.plist" "$DSLOCAL_USERS/$TEST_USER.plist" &&
        chown root:wheel "$DSLOCAL_USERS/$TEST_USER.plist" && chmod 600 "$DSLOCAL_USERS/$TEST_USER.plist" ||
        stop "没有放回账户记录。"
    home=$(cat "$MAIN_STATE/fvtest.home" 2>/dev/null)
    if [ -n "$home" ] && [ -d "$MAIN_STATE/fvtest-home" ] && [ ! -e "$home" ]; then
        mv "$MAIN_STATE/fvtest-home" "$home" || stop "没有放回个人文件夹。"
    fi
    if [ "$(cat "$MAIN_STATE/fvtest.admin" 2>/dev/null)" = yes ]; then
        dscl . -append /Groups/admin GroupMembership "$TEST_USER" && dscl . -append /Groups/admin GroupMembers "$uuid" ||
            stop "没有恢复管理员身份。"
    fi
    rm -f "${MAIN_STATE:?}/fvtest.plist" "${MAIN_STATE:?}/fvtest.uuid" "${MAIN_STATE:?}/fvtest.home" "${MAIN_STATE:?}/fvtest.admin"
    sync
    ok "fvtest 已放回。重启平板后生效。"
}

explain_restore_main() { cat <<TEXT
给主账户补回 ${TAG}。它随即按密码哈希登录，自动登录照常；已取得的凭据保留在卷上，以后 untag-main 可以重新启用。
内核不提供凭据时（启动参数 aks-fv=0）opd-unlockd 启动时也会自动补上。
TEXT
}
step_restore_main() {
    read_state
    if has_tag "$MAIN_AUTH"; then ok "$MAIN 已经带着标记"; return 0; fi
    dscl . -append "/Users/$MAIN" AuthenticationAuthority "$TAG" || stop "没有补上标记。"
    has_tag "$(authority "$MAIN")" || stop "$MAIN 仍然没有标记。"
    ok "$MAIN 带回了标记"
}

main_usage() {
    say "用法：aks-main-enable.sh 步骤 [--run]"
    say "不加 --run 只打印这一步将要做的事。步骤：$MAIN_STEPS"
}

main_enable() {
    local step=${1:-} run=0 name function
    [ $# -le 2 ] || { main_usage; exit 2; }
    case ${2:-} in '') ;; --run) run=1 ;; *) main_usage; exit 2 ;; esac
    for name in $MAIN_STEPS; do
        [ "$name" = "$step" ] || continue
        function=$(printf '%s' "$step" | tr - _)
        say "== $step"
        "explain_$function"
        if [ "$run" = 0 ]; then say "（只打印，没有执行。加 --run 执行。）"; return 0; fi
        [ "$(id -u)" = 0 ] || stop "需要用 sudo 运行。"
        PATH=/usr/bin:/bin:/usr/sbin:/sbin
        export PATH
        cd / || exit 1
        [ ! -L "$MAIN_STATE" ] || stop "$MAIN_STATE 是符号链接。"
        if [ "$step" != preflight ]; then
            mkdir -p "$MAIN_STATE" && chown root:wheel "$MAIN_STATE" && chmod 700 "$MAIN_STATE" || stop "不能准备 ${MAIN_STATE}。"
        fi
        "step_$function"
        say "== $step 完成"
        return 0
    done
    main_usage
    exit 2
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then main_enable "$@"; fi
