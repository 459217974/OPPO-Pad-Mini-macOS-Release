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
# by itself while another account has one. The test account fvtest of aks-fv-check.sh holds the only one. Two ways:
#   grant, the first choice: fvtest loses its tag ;DisabledTags;SecureToken and gets a password the user knows
#     (aks-fv-check.sh untag, set-password), the main account loses its tag (untag-main), and the user runs
#     sysadminctl -secureTokenOn on the tablet with fvtest as the admin (grant-main prints the command). Apple supports
#     this, and a refused grant changes nothing.
#   retire, the second choice: fvtest, tagged, is deleted, the login record it leaves is purged, the main account loses
#     its tag, and after a restart its next password login, automatic login included, gets the first credential.
#
# The script never reads, stores or passes a password and does not restart the tablet. Only rollback-fv and
# undo-rollback-fv write boot arguments (aks-fv=0 in unixnu.toml on unixnu_esp). Automatic login and /etc/kcpassword are
# never written, and the password hash of the main account is never touched.
set -u

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=aks-fv-check.sh
. "$HERE/aks-fv-check.sh"

FV_STATE=$STATE
MAIN_STATE=/private/var/root/opd-aks-main
DSLOCAL_USERS=/private/var/db/dslocal/nodes/Default/users
MAIN_STEPS="preflight backup untag-main grant-main confirm-main finish retire-fvtest restore-fvtest restore-main rollback-fv undo-rollback-fv"
ESP_MOUNT=/private/tmp/opd-aks-esp
# DarwinBoot keeps the command line in 1024 bytes with its terminating zero (scripts/prepare_esp_upgrade.py).
MAX_BOOT_ARGS_BYTES=1019

# ---- Pure functions (tests/test_aks_main_enable.py) ----

# pick_main_user AUTOLOGIN EXISTS UID501: the account opd-unlockd treats as the main one. The auto-login account when it
# exists (yes/no), otherwise the account with uid 501.
pick_main_user() {
    if [ -n "$1" ] && [ "$2" = yes ]; then echo "$1"; else echo "$3"; fi
}

# next_step KERNEL FV COUNT FVREC MAIN MAINTAG MAINREC: the next step, on the grant way where it applies.
#   KERNEL  yes when kern.opd2515_aks_fv is 1
#   FV      absent, or credential_state of fvtest (none, disabled, active)
#   COUNT   login records on the data volume
#   FVREC   yes when one of them belongs to fvtest (alive or saved by retire-fvtest)
#   MAIN    credential_state of the main account; MAINTAG yes when it has the tag; MAINREC yes when it has a record
next_step() {
    local only_fv=no
    [ "$1" = yes ] || { echo kernel; return; }
    case $5 in
        active) if [ "$7" != yes ]; then echo broken; elif [ "$2" = absent ]; then echo done; else echo finish; fi; return ;;
        disabled) if [ "$7" = yes ]; then echo untag-main; else echo broken; fi; return ;;
    esac
    [ "$7" = no ] || { echo broken; return; }
    [ "$3" = 1 ] && [ "$4" = yes ] && only_fv=yes
    case $2 in
        disabled)
            if [ "$only_fv" = yes ]; then echo untag-fvtest; elif [ "$3" = 0 ]; then echo retire-fvtest; else echo blocked; fi ;;
        active)
            if [ "$only_fv" != yes ]; then echo blocked; elif [ "$6" = yes ]; then echo set-password; else echo grant; fi ;;
        none)
            if [ "$3" = 0 ] || [ "$only_fv" = yes ]; then echo retire-fvtest; else echo blocked; fi ;;
        absent)
            if [ "$3" = 0 ]; then
                if [ "$6" = yes ]; then echo untag-main; else echo login; fi
            elif [ "$only_fv" = yes ]; then echo retire-fvtest
            else echo blocked
            fi ;;
        *) echo blocked ;;
    esac
}

# retire_ready FV COUNT FVREC MAIN MAINTAG MAINREC: yes when retire-fvtest may run. fvtest must not hold a working
# credential, the volume must hold no record but its own, and the main account must be tagged and have no credential.
retire_ready() {
    case $1 in disabled|none|absent) ;; *) echo no; return ;; esac
    if [ "$4" = none ] && [ "$5" = yes ] && [ "$6" = no ] && { [ "$2" = 0 ] || { [ "$2" = 1 ] && [ "$3" = yes ]; }; }; then
        echo yes
    else
        echo no
    fi
}

explain_next() {
    case $1 in
        kernel) echo "内核不提供账户凭据：装上默认打开凭据的内核，或去掉启动参数里的 aks-fv=0（undo-rollback-fv），重启后再来。" ;;
        untag-fvtest) echo "下一步（首选做法）：在平板的终端里依次运行 sudo bash aks-fv-check.sh untag --run 和 sudo bash aks-fv-check.sh set-password --run，再运行 untag-main。备选做法：backup，然后 retire-fvtest。" ;;
        set-password) echo "fvtest 的凭据生效着。用 aks-fv-check.sh set-password 给 fvtest 设过一个你知道的密码之后，下一步：untag-main，然后 grant-main。" ;;
        grant) echo "主账户已去掉标记，fvtest 的凭据生效着。下一步：grant-main，按它打印的命令在平板的终端里授予凭据。" ;;
        retire-fvtest) echo "下一步（备选做法）：backup，然后 retire-fvtest。" ;;
        untag-main) echo "下一步：untag-main。" ;;
        login) echo "主账户已去掉标记、卷上没有记录：重启平板，自动登录会让它取得凭据；停在登录界面时输一次登录密码。然后运行 confirm-main。" ;;
        finish) echo "主账户已有凭据。下一步：aks-fv-check.sh backup --run 刷新它的账户快照，再 aks-fv-check.sh delete --run 删除 fvtest，然后 finish。" ;;
        done) echo "主账户已有凭据，fvtest 已删除。还没运行过 finish 的话，运行它清理 fvtest 的剩余文件。" ;;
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

# Sets MAIN, MAIN_UUID, MAIN_AUTH, FV_STATE_NOW, FV_UUID, NEXT, RETIRE and the volume record variables.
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
    RETIRE=$(retire_ready "$FV_STATE_NOW" "$VOLUME_COUNT" "$fvrec" "$(credential_state "$MAIN_AUTH")" "$maintag" "$mainrec")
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
    if [ "$RETIRE" = yes ]; then say "  备选做法 retire-fvtest 的条件也满足。"; fi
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
    ditto /private/var/db/dslocal "$target/dslocal" ||
        stop "读不了 dslocal。经 SSH 运行时，给 sshd-keygen-wrapper 打开「完全磁盘访问权限」。"
    # opendirectoryd may write a record while it is copied.
    diff -rq /private/var/db/dslocal "$target/dslocal" >/dev/null ||
        stop "复制出的 dslocal 和原目录不同，多半是复制时正好有账户数据写入。重新运行 backup。"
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
备选做法，首选是 grant-main。
要求：内核提供凭据、已备份、fvtest 是 aks-fv-check.sh 建的并且带着 ${TAG}、卷上只有它的登录记录、主账户带着标记。
保存 fvtest 的账户记录、个人文件夹和管理员身份到 ${MAIN_STATE}，取消它的管理员身份，删除账户，
再让 opendirectoryd 删掉没有对应账户的登录记录。结束时卷上应没有登录记录。主账户不变。
删除带标记的最后一个凭据账户、清掉它的记录，都只有静态分析依据；fvtest 的记录类型是 Unknown，可能清不掉。
TEXT
}
step_retire_fvtest() {
    local mark home
    check_system; check_unlockd; need_provided; need_main_backup
    read_state
    [ "$RETIRE" = yes ] || stop "现在不能 retire-fvtest。$(explain_next "$NEXT")"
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
            if [ "$(cat "$MAIN_STATE/fvtest.admin")" = yes ]; then
                dseditgroup -o edit -a "$TEST_USER" -t user admin && is_admin "$TEST_USER" ||
                    stop "opendirectoryd 拒绝删除 ${TEST_USER}，而它的管理员身份没有恢复。手动执行：sudo dseditgroup -o edit -a $TEST_USER -t user admin"
            fi
            rm -f "${MAIN_STATE:?}/fvtest.plist" "${MAIN_STATE:?}/fvtest.uuid" "${MAIN_STATE:?}/fvtest.home" "${MAIN_STATE:?}/fvtest.admin"
            stop "opendirectoryd 拒绝删除 ${TEST_USER}，它的管理员身份已恢复，什么都没有改。"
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
只去掉主账户的 ${TAG}，要求内核提供凭据、已备份。两种情况：
首选做法：fvtest 的凭据生效、卷上只有它的记录、已用 aks-fv-check.sh set-password 给它设了你知道的密码。
  有别的凭据记录时 opendirectoryd 不会自动授予，所以去掉标记后什么都不发生，下一步是 grant-main。
备选做法：fvtest 已由 retire-fvtest 删除、卷上没有记录。之后重启平板，自动登录会让主账户取得第一个凭据；
  开机停在登录界面时输一次登录密码。opendirectoryd 每次启动只尝试一次，同一次开机里输密码不起作用。
TEXT
}
step_untag_main() {
    check_system; check_unlockd; need_provided; need_main_backup
    read_state
    case $NEXT in untag-main|set-password) ;; *) stop "$(explain_next "$NEXT")" ;; esac
    check_other_admins
    if [ "$(credential_state "$MAIN_AUTH")" = none ]; then need_main_plain; fi
    dscl . -delete "/Users/$MAIN" AuthenticationAuthority "$TAG" || stop "没有去掉 $MAIN 的标记。"
    has_tag "$(authority "$MAIN")" && stop "$MAIN 仍带着标记。"
    ok "$MAIN 的标记已去掉"
    boot_session >"$MAIN_STATE/untag-boot"
    if [ "$FV_STATE_NOW" = active ]; then
        say "  下一步：grant-main。不用重启。"
    else
        say "  现在重启平板，然后运行 confirm-main。"
    fi
}

explain_grant_main() {
    local main
    main=$(main_user 2>/dev/null)
    main=${main:-主账户}
    cat <<TEXT
首选做法的授予。要求：内核提供凭据、fvtest 的凭据生效、${main} 没有标记也没有凭据、卷上只有 fvtest 的记录。
这一步只检查状态并打印命令，不执行任何改动。在平板上打开「终端」，运行：

    sysadminctl -secureTokenOn ${main} -password - -adminUser fvtest -adminPassword -

它会先后要两个密码，提示里写着账户名：${main} 的输它自己的登录密码，fvtest 的输用 set-password 设的密码。
终端里输入密码时屏幕上什么都不显示（没有圆点），用屏幕键盘输完点回车即可。
密码不对时 sysadminctl 报错退出，什么都没有改，重新运行即可。成功后运行 confirm-main。
TEXT
}
step_grant_main() {
    check_system; check_unlockd; need_provided
    read_state
    [ "$NEXT" = grant ] || stop "$(explain_next "$NEXT")"
    token_enabled "$TEST_USER" || stop "sysadminctl 没有报告 $TEST_USER 的 SecureToken 为 ENABLED，它不能授权。"
    ok "$MAIN 没有标记，$TEST_USER 的凭据生效，卷上只有它的记录"
    cat <<TEXT
  在平板的终端里运行：
    sysadminctl -secureTokenOn $MAIN -password - -adminUser $TEST_USER -adminPassword -
TEXT
}

explain_confirm_main() { echo "只读检查：主账户有生效的凭据、卷上有它的登录记录，并从 opendirectoryd 的日志找授予记录。"; }
step_confirm_main() {
    local since
    check_system
    read_state
    since=$(date -r "$(sysctl -n kern.boottime | sed -E 's/.*sec = ([0-9]+).*/\1/')" '+%Y-%m-%d %H:%M:%S')
    log show --start "$since" --style compact --info --predicate \
        'process == "opendirectoryd" AND (eventMessage CONTAINS "SEP credential" OR eventMessage CONTAINS "SecureToken")' \
        2>/dev/null | grep -F "$MAIN_UUID" | tail -3 | sed 's/^/  日志：/'
    case $NEXT in
        finish|done) ;;
        login)
            # opendirectoryd decides once per start whether to add the first credential.
            if [ "$(cat "$MAIN_STATE/untag-boot" 2>/dev/null)" = "$(boot_session)" ]; then
                stop "去掉标记之后还没有重启。opendirectoryd 在这次开机里已经判断过「不添加」，重启后再来。"
            fi
            stop "$MAIN 还没有取得凭据。在登录界面或终端（dscl . -authonly $MAIN）输一次登录密码，再运行这一步。" ;;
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
    [ "$FV_STATE_NOW" = absent ] ||
        stop "$TEST_USER 还在。主账户已有凭据：先 aks-fv-check.sh backup --run，再 aks-fv-check.sh delete --run 删除它。"
    rm -f "${MAIN_STATE:?}/fvtest.plist" "${MAIN_STATE:?}/fvtest.uuid" "${MAIN_STATE:?}/fvtest.home" "${MAIN_STATE:?}/fvtest.admin"
    rm -rf "${MAIN_STATE:?}/fvtest-home"
    rm -f "${FV_STATE:?}/password" "${FV_STATE:?}/password.next" "${FV_STATE:?}/wrong" "${FV_STATE:?}/old" \
        "${FV_STATE:?}/mark" "${FV_STATE:?}/boot" "${FV_STATE:?}/others" "${FV_STATE:?}/backup.ok"
    ok "fvtest 的剩余文件已删除"
    say "  备份还在 $MAIN_STATE/backup-* 和 $FV_STATE/backup-*，含密码哈希和钥匙串，不需要时自行删除。"
}

explain_restore_fvtest() { cat <<TEXT
备选做法里 retire-fvtest 删除了 fvtest、卷上却还留着它的登录记录时用。把保存的账户记录、个人文件夹和管理员身份放回去。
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
只做一件事：给主账户补回 ${TAG}，不检查别的状态。补上后它按密码哈希登录，自动登录照常。
主账户没有凭据时一定能补上。主账户是唯一的凭据账户、内核又提供凭据时，opendirectoryd 可能拒绝
（日志 "User is the last SEP credential user, cannot disable"），这时运行 rollback-fv 再重启：内核不提供凭据时
opd-unlockd 会补上标记，fvtest 是唯一凭据账户时这样回退真机演练过。手动命令：
    sudo dscl . -append /Users/<主账户> AuthenticationAuthority '${TAG}'
TEXT
}
step_restore_main() {
    local main
    main=$(main_user)
    [ -n "$main" ] && user_exists "$main" || stop "找不到主账户。"
    if has_tag "$(authority "$main")"; then ok "$main 已经带着标记"; return 0; fi
    dscl . -append "/Users/$main" AuthenticationAuthority "$TAG"
    has_tag "$(authority "$main")" ||
        stop "$main 没有补上标记。主账户是唯一的凭据账户时 opendirectoryd 会拒绝：运行 rollback-fv，然后重启平板。"
    ok "$main 带回了标记"
}

# toml_fv0 add|del: unixnu.toml on stdin, written to stdout with aks-fv=0 appended to (or taken from) the args of the
# entries macos-stable and macos-next. Their other aks-fv tokens go too. Fails when an args value would take more than
# MAX_BOOT_ARGS_BYTES.
toml_fv0() {
    LC_ALL=C awk -v op="$1" -v max="$MAX_BOOT_ARGS_BYTES" '
        /^[ \t]*\[/ { mac = 0 }
        /^[ \t]*id[ \t]*=[ \t]*"macos-(stable|next)"[ \t]*$/ { mac = 1 }
        mac && /^args = "/ {
            s = $0; sub(/^args = "/, "", s); sub(/"[ \t]*$/, "", s)
            n = split(s, p, " "); o = ""
            for (i = 1; i <= n; i++) if (p[i] != "aks-fv" && p[i] !~ /^aks-fv=/) o = o (o == "" ? "" : " ") p[i]
            if (op == "add") o = o " aks-fv=0"
            if (length(o) > max) bad = 1
            print "args = \"" o "\""
            next
        }
        { print }
        END { exit bad ? 9 : 0 }'
}

# Edits unixnu.toml on unixnu_esp the way the kernel installs do: write lease, private mount, read back, fsck_msdos -n.
edit_boot_args() {
    local dev mounted old new toml changed
    sysctl -n kern.opd2515.esp_rw_lease >/dev/null 2>&1 || stop "没有 kern.opd2515.esp_rw_lease，这不是目标平板。"
    # By driver, not by disk number: the numbers change between boots.
    dev=$(ioreg -r -c Opd2515EspBlockDevice -l | awk -F'"' '/"BSD Name" = / && !n {n = $4} END {print n}')
    [ -n "$dev" ] || stop "找不到启动分区。"
    dev=/dev/$dev
    ESP_DEV=$dev
    mounted=$(mount | awk -v d="$dev on " 'index($0, d) == 1 {print; exit}')
    [ -z "$mounted" ] || stop "启动分区正挂载着（${mounted}）。先 sudo diskutil unmount $dev 再来。"
    old="$MAIN_STATE/unixnu.toml.$(date +%Y%m%d-%H%M%S)"
    new="$old.new"
    mkdir -p "$ESP_MOUNT" || stop "不能创建 ${ESP_MOUNT}。"
    trap 'diskutil unmount "$ESP_DEV" >/dev/null 2>&1; sysctl kern.opd2515.esp_rw_lease=0 >/dev/null 2>&1' EXIT
    sysctl kern.opd2515.esp_rw_lease=180 >/dev/null || stop "拿不到启动分区的写入许可。"
    sleep 1
    diskutil mount -mountOptions nobrowse -mountPoint "$ESP_MOUNT" "$dev" >/dev/null || stop "挂不上启动分区。"
    toml="$ESP_MOUNT/EFI/UniXNU/unixnu.toml"
    cp "$toml" "$old" || stop "读不到 unixnu.toml。"
    toml_fv0 "$1" <"$old" >"$new" || stop "启动参数会超过 $MAX_BOOT_ARGS_BYTES 字节，没有写入。"
    [ "$(wc -l <"$old")" = "$(wc -l <"$new")" ] || stop "行数变了，没有写入。"
    diff "$old" "$new" | grep '^>' | grep -qv '^> args = "' && stop "改动超出 args 行，没有写入。"
    changed=$(diff "$old" "$new" | grep -c '^>')
    if [ "$changed" = 0 ]; then ok "启动参数已经是这样，没有改动"; return 0; fi
    { cp "$new" "$toml.tmp" && cmp -s "$new" "$toml.tmp" && mv -f "$toml.tmp" "$toml"; } ||
        stop "没有写入 unixnu.toml。原文件在 ${old}。"
    sync
    diskutil unmount "$dev" >/dev/null || stop "卸载启动分区失败，先别重启。原文件在 ${old}。"
    { diskutil mount readOnly -mountOptions nobrowse -mountPoint "$ESP_MOUNT" "$dev" >/dev/null && cmp -s "$new" "$toml"; } ||
        stop "读回的 unixnu.toml 和要写的不同，先别重启。原文件在 ${old}。"
    diskutil unmount "$dev" >/dev/null
    fsck_msdos -n "${dev/disk/rdisk}" >/dev/null 2>&1 || stop "启动分区检查报错，先别重启。原文件在 ${old}。"
    sysctl kern.opd2515.esp_rw_lease=0 >/dev/null
    ok "改了 $changed 个启动项，原文件在 $old"
}

explain_rollback_fv() { cat <<TEXT
回退：让内核不提供账户凭据。给启动分区 unixnu.toml 里 macos-stable 和 macos-next 两个启动项的 args 末尾加上
aks-fv=0（9 个字符，每项上限 $MAX_BOOT_ARGS_BYTES 字节），原文件保存到 ${MAIN_STATE}。写法和装内核相同：
拿 kern.opd2515.esp_rw_lease 写入许可，挂到 ${ESP_MOUNT}，写完读回核对，再 fsck_msdos -n。
不重启平板：之后重启才生效。重启后 opd-unlockd 给主账户和有凭据的账户补上 ${TAG}，它们按密码哈希登录。
升级内核时手加的 aks-fv=0 会保留下来；不再需要时运行 undo-rollback-fv 再重启。
TEXT
}
step_rollback_fv() {
    ( check_unlockd ) || say "  opd-unlockd 不能确认在运行：重启后用 restore-main 手动补标记。"
    edit_boot_args add
    say "  现在重启平板。重启后 sysctl kern.opd2515_aks_fv 应为 0，约 2 分钟内主账户带上标记（restore-main 可以确认）。"
}

explain_undo_rollback_fv() { cat <<TEXT
去掉 rollback-fv 加上的 aks-fv=0（macos-stable 和 macos-next 两项），原文件保存到 ${MAIN_STATE}。写法同 rollback-fv。
重启后内核提供凭据。标记不会自动去掉，带标记的账户仍按密码哈希登录。
TEXT
}
step_undo_rollback_fv() {
    edit_boot_args del
    say "  现在重启平板，之后 sysctl kern.opd2515_aks_fv 应为 1。"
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
