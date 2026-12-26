#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Checks the account credentials (aks-fv, docs/ACCOUNT_CREDENTIALS.md) on the tablet with a test account.
#
#   aks-fv-check.sh STEP          prints what the step does and changes nothing
#   sudo aks-fv-check.sh STEP --run
#
# One step per call. A step that finds something unexpected stops and leaves everything as it is. The passwords of the
# test account are random, stay in files that only root can read, and are never printed or passed as an argument.
# Boot arguments, automatic login and /etc/kcpassword are never written; the script does not restart the tablet.
set -u
umask 077

TEST_USER=fvtest
STATE=/private/var/root/opd-aks-fv-check
# Interfaces checked against 26C5035r. 26C91 has the same opendirectoryd, PlistFile.bundle and sysadminctl as 26C62, and
# the same AppleKeyStore framework code; 26C62 has the same libaks code as 26C5035r.
WANT_BUILDS="26C5035r 26C91"
DATA=/System/Volumes/Data
UNLOCKD="/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd"
UNLOCKD_LABEL=org.unixnu.opd-unlockd
TAG=';DisabledTags;SecureToken'
STEPS="preflight backup create verify change-password set-password lockout after-reboot rollback-check untag demote delete"

say()  { printf '%s\n' "$*"; }
ok()   { printf '  [通过] %s\n' "$*"; }
stop() { printf '  [停止] %s\n' "$*" >&2; exit 1; }

# ---- Pure functions: text in, answer out (tests/test_aks_fv_check.py) ----

# The last value of a boot argument, as the kernel takes it; nothing if it is absent.
boot_arg() {
    local name=$1 word value=
    set -f
    for word in $2; do
        case $word in "$name="*) value=${word#*=} ;; esac
    done
    set +f
    printf '%s' "$value"
}
is_one() { case $1 in 1|0x1) return 0 ;; esac; return 1; }

# The argument is the AuthenticationAuthority text of dscl.
has_hash()  { printf '%s' "$1" | grep -qF ';ShadowHash;'; }
has_tag()   { printf '%s' "$1" | grep -qF "$TAG"; }
has_token() { printf '%s' "$1" | grep -qE '(^|[[:space:]]);SecureToken;'; }
credential_state() {
    if ! has_token "$1"; then echo none
    elif has_tag "$1"; then echo disabled
    else echo active
    fi
}

# Without the tag an account that has a password would get a credential at its next login.
could_gain_credential() { has_hash "$1" && ! has_tag "$1" && ! has_token "$1"; }

# delete_verdict STATE RECORD PROVIDED OTHERS: credential state of the test account, whether the volume holds a record
# for it (yes/no), whether the kernel answers (yes/no), number of other accounts with a working credential.
delete_verdict() {
    if [ "$1" = none ] && [ "$2" = no ]; then echo ok; return; fi
    if [ "$3" != yes ]; then echo kernel; return; fi
    if [ "$1" != active ]; then echo tagged; return; fi
    if ! [ "$4" -ge 1 ] 2>/dev/null; then echo last; return; fi
    echo ok
}

# auth_result UUID: reads opendirectoryd log lines and tells what happened to the credential of that account.
auth_result() {
    local text
    text=$(grep -iF "$1")
    if printf '%s' "$text" | grep -qF 'Successful SecureToken authentication'; then echo success
    elif printf '%s' "$text" | grep -qF 'account temporarily locked'; then echo locked
    elif printf '%s' "$text" | grep -qF 'Failed SecureToken authentication'; then echo failed
    else echo none
    fi
}

# The new password typed by the user: 8 to 128 printable ASCII characters without spaces.
usable_password() {
    local LC_ALL=C
    [ "${#1}" -ge 8 ] && [ "${#1}" -le 128 ] || return 1
    case $1 in *[!\!-~]*) return 1 ;; esac
    return 0
}

# ---- Commands that ask for passwords ----

# answer PROMPT FILE [PROMPT FILE]... -- COMMAND...   Answers each prompt with the first line of its file. The output of
# the command is shown only if ANSWER_SHOW=1, with the answers replaced. Returns the status of the command, 124 if a
# prompt did not appear or the command did not end.
answer() {
    ANSWER_SHOW=${ANSWER_SHOW:-0} /usr/bin/expect -f /dev/stdin "$@" <<'EXPECT'
    log_user 0
    set timeout 60
    set prompts {}
    while {[llength $argv]} {
        set word [lindex $argv 0]
        if {$word eq "--"} { set argv [lrange $argv 1 end]; break }
        set channel [open [lindex $argv 1] r]
        set line ""
        gets $channel line
        close $channel
        lappend prompts $word $line
        set argv [lrange $argv 2 end]
    }
    set output ""
    proc finish {status} {
        global output prompts env
        if {$env(ANSWER_SHOW) eq "1"} {
            foreach {prompt secret} $prompts {
                if {$secret ne ""} { set output [string map [list $secret "<password>"] $output] }
            }
            puts $output
        }
        exit $status
    }
    eval spawn -noecho $argv
    foreach {prompt secret} $prompts {
        expect {
            -re $prompt { append output $expect_out(buffer); after 300; send -- "$secret\r" }
            timeout { finish 124 }
            eof { append output $expect_out(buffer); finish [lindex [wait] 3] }
        }
    }
    expect {
        eof { append output $expect_out(buffer) }
        timeout { finish 124 }
    }
    finish [lindex [wait] 3]
EXPECT
}

# ---- What the tablet says ----

authority()  { dscl . -read "/Users/$1" AuthenticationAuthority 2>/dev/null; }
user_exists() { dscl . -read "/Users/$1" UniqueID >/dev/null 2>&1; }
user_uuid()  { dscl . -read "/Users/$1" GeneratedUID 2>/dev/null | awk '/^GeneratedUID:/{print $2}'; }
other_users() { dscl . -list /Users UniqueID | awk -v t="$TEST_USER" '$2 >= 500 && $1 != t {print $1}'; }
provided()   { [ "$(sysctl -n kern.opd2515_aks_fv 2>/dev/null)" = 1 ]; }
token_enabled() { sysadminctl -secureTokenStatus "$1" 2>&1 | grep -qF 'is ENABLED'; }
boot_session() { sysctl -n kern.bootsessionuuid; }

# The records on the data volume. Stops when they cannot be read: "no record" must not be a guess.
read_volume_records() {
    VOLUME_RECORDS=$(diskutil apfs listCryptoUsers -plist "$DATA") || stop "读不到数据卷上的登录记录。"
    VOLUME_COUNT=$(printf '%s' "$VOLUME_RECORDS" | plutil -extract Users raw -o - -) || stop "读不到数据卷上的登录记录。"
}
volume_record() { printf '%s' "$VOLUME_RECORDS" | grep -qiF "$1"; }

others_snapshot() {
    local user
    for user in $(other_users); do
        printf '== %s\n' "$user"
        authority "$user"
    done
    printf '== autoLoginUser\n'
    defaults read /Library/Preferences/com.apple.loginwindow autoLoginUser 2>/dev/null || echo none
}

check_others_unchanged() {
    local now
    now=$(others_snapshot)
    [ "$now" = "$(cat "$STATE/others")" ] ||
        stop "其他账户的 AuthenticationAuthority 或自动登录账户与备份时不同。备份之后自己改过账户的话，重新运行 backup；否则加上 aks-fv=0 重启。"
    ok "其他账户的登录方式和自动登录账户与备份时相同"
}

check_system() {
    local build args data value
    build=$(sw_vers -buildVersion)
    case " $WANT_BUILDS " in *" $build "*) ;; *) stop "系统是 ${build}，接口只按 $WANT_BUILDS 核对过。" ;; esac
    args=$(sysctl -n kern.bootargs)
    is_one "$(boot_arg aks "$args")" || stop "启动参数没有 aks=1。"
    is_one "$(boot_arg acm_fastsim "$args")" || stop "启动参数没有 acm_fastsim=1。"
    value=$(boot_arg aks-keybag "$args")
    case $value in ''|0|0x0) ;; *) stop "启动参数有 aks-keybag=${value}，它的校验不和密码绑定。去掉后再来。" ;; esac
    ok "系统 ${build}，启动参数 aks=1 acm_fastsim=1，没有打开 aks-keybag"
    fdesetup status | grep -qF 'FileVault is Off' || stop "FileVault 没有关闭。"
    data=$(diskutil info -plist "$DATA") || stop "读不到数据卷的信息。"
    for value in Encryption FileVault; do
        [ "$(printf '%s' "$data" | plutil -extract "$value" raw -o - -)" = false ] || stop "数据卷的 $value 不是 false。"
    done
    ok "FileVault 关闭，数据卷没有加密"
}

# The installed opd-unlockd must read kern.opd2515_aks_fv, and the running one must be that same file: install.sh puts
# a new file in place, so an old process keeps another inode.
check_unlockd() {
    local pid inode
    [ -f "$UNLOCKD" ] || stop "没有安装 opd-unlockd。"
    grep -aqF kern.opd2515_aks_fv "$UNLOCKD" || stop "opd-unlockd 不认识 kern.opd2515_aks_fv。先更新它。"
    pid=$(launchctl print "system/$UNLOCKD_LABEL" 2>/dev/null | awk '/^[[:space:]]*pid = /{print $3; exit}')
    [ -n "$pid" ] || stop "opd-unlockd 没有运行。"
    inode=$(stat -f %i "$UNLOCKD")
    lsof -a -p "$pid" -d txt -F i 2>/dev/null | grep -qx "i$inode" || stop "正在运行的 opd-unlockd 不是安装的那个文件。重启平板后再来。"
    ok "opd-unlockd 认识 kern.opd2515_aks_fv，并且正在运行（PID ${pid}）"
}

check_others_tagged() {
    local user text count=0
    for user in $(other_users); do
        text=$(authority "$user")
        [ -n "$text" ] || stop "读不到账户 $user 的 AuthenticationAuthority。"
        could_gain_credential "$text" && stop "账户 $user 没有 ${TAG}，内核提供凭据时它登录就可能取得凭据。"
        count=$((count + 1))
    done
    [ "$count" -gt 0 ] || stop "没有找到主账户。"
    ok "其余 $count 个账户都不会自动取得凭据"
}

common() { check_system; check_unlockd; check_others_tagged; }

need_backup()   { [ -f "$STATE/backup.ok" ] || stop "还没有备份，先运行 backup。"; check_others_unchanged; }
need_provided() { provided || stop "kern.opd2515_aks_fv 不是 1。去掉启动参数里的 aks-fv=0 重启后再来。"; ok "内核提供账户凭据"; }
need_test_user() {
    local mark
    user_exists "$TEST_USER" || stop "没有账户 ${TEST_USER}，先运行 create。"
    mark=$(cat "$STATE/mark" 2>/dev/null)
    [ -n "$mark" ] || stop "没有创建 $TEST_USER 的记录，不动它。"
    dscl . -read "/Users/$TEST_USER" RealName | grep -qF "$mark" || stop "$TEST_USER 不是这个脚本创建的，不动它。"
    TEST_UUID=$(user_uuid "$TEST_USER")
    [ -n "$TEST_UUID" ] || stop "读不到 $TEST_USER 的 UUID。"
}
need_active() {
    [ "$(credential_state "$(authority "$TEST_USER")")" = active ] || stop "$TEST_USER 没有生效的凭据（没有取得，或带有 ${TAG}）。"
    token_enabled "$TEST_USER" || stop "sysadminctl 没有报告 $TEST_USER 的 SecureToken 为 ENABLED。"
}

# ---- Password checks ----

# A login also passes with the password hash alone, so the exit status does not show that the credential works. The log
# of opendirectoryd does. Sets AUTH_RC and AUTH_LOG.
authenticate() {
    local since try
    sleep 2
    since=$(date '+%Y-%m-%d %H:%M:%S')
    answer 'assword:' "$1" -- /usr/bin/dscl . -authonly "$TEST_USER"
    AUTH_RC=$?
    [ "$AUTH_RC" != 124 ] || stop "dscl 没有在 60 秒内完成。"
    AUTH_LOG=none
    [ "$2" = log ] || return 0
    for try in 1 2 3 4 5; do
        AUTH_LOG=$(log show --start "$since" --style compact --info --predicate \
            'process == "opendirectoryd" AND (eventMessage CONTAINS "SecureToken authentication for" OR eventMessage CONTAINS "Verifier state for")' \
            2>/dev/null | auth_result "$TEST_UUID")
        [ "$AUTH_LOG" = none ] || break
        sleep 2
    done
}

must_pass() {
    authenticate "$1" "$3"
    [ "$AUTH_RC" = 0 ] || stop "$2 没有通过（dscl 返回 ${AUTH_RC}，日志 ${AUTH_LOG}）。"
    [ "$3" != log ] || [ "$AUTH_LOG" = success ] || stop "$2 通过了，但日志里没有凭据校验成功（${AUTH_LOG}）：这次只核对了密码哈希。"
    ok "$2 通过"
}
must_fail() {
    authenticate "$1" "$3"
    [ "$AUTH_RC" != 0 ] && [ "$AUTH_LOG" != success ] ||
        stop "严重：$2 通过了（dscl 返回 ${AUTH_RC}，日志 ${AUTH_LOG}）。加上 aks-fv=0 重启，不要继续使用。"
    [ "$3" != log ] || [ "$AUTH_LOG" != none ] || stop "$2 被拒绝，但日志里没有凭据校验的记录，不能确认凭据参与了核对。"
    ok "$2 被拒绝"
}

new_secret() {
    openssl rand -hex 16 >"$1" && [ "$(tr -d '\n' <"$1" | wc -c | tr -d ' ')" = 32 ] || stop "没有生成随机密码。"
}

# After an interrupted password change either password can be the valid one.
settle_password() {
    [ -s "$STATE/password.next" ] || return 0
    authenticate "$STATE/password.next" nolog
    if [ "$AUTH_RC" = 0 ]; then mv -f "$STATE/password.next" "$STATE/password"; ok "上次改密已经生效"; return; fi
    authenticate "$STATE/password" nolog
    [ "$AUTH_RC" = 0 ] || stop "新旧密码都不能登录，两个文件都保留在 ${STATE}。"
    rm -f "${STATE:?}/password.next"
    ok "上次改密没有生效，仍是原密码"
}

check_passwords() {  # $1: log if the kernel provides credentials
    must_pass "$STATE/password" "正确密码" "$1"
    new_secret "$STATE/wrong"
    must_fail "$STATE/wrong" "错误密码" "$1"
    must_fail /dev/null "空密码" nolog
    must_pass "$STATE/password" "输错之后的正确密码" "$1"
}

# Changes the password to the one in password.next, as the account itself.
change_to_next() {
    local rc
    cp "$STATE/password" "$STATE/old" || stop "写不了 ${STATE}。"
    ANSWER_SHOW=1 answer '[Oo]ld [Pp]assword:' "$STATE/password" '[Nn]ew [Pp]assword:' "$STATE/password.next" \
        '[Nn]ew [Pp]assword:' "$STATE/password.next" -- /usr/bin/sudo -u "$TEST_USER" /usr/bin/passwd
    rc=$?
    [ "$rc" = 0 ] || say "  passwd 返回 ${rc}，核对现在是哪个密码。"
    authenticate "$STATE/password.next" log
    if [ "$AUTH_RC" != 0 ]; then
        settle_password
        stop "改密没有生效。"
    fi
    mv -f "$STATE/password.next" "$STATE/password"
    [ "$AUTH_LOG" = success ] || stop "新密码能登录，但日志里没有凭据校验成功（${AUTH_LOG}）。"
    ok "新密码通过"
    must_fail "$STATE/old" "旧密码" log
    rm -f "${STATE:?}/old"
    must_pass "$STATE/password" "新密码（再次）" log
}

ready_for_passwords() { common; need_backup; need_provided; need_test_user; need_active; settle_password; }

# ---- Steps ----

plan_preflight() { cat <<TEXT
只读检查：系统版本、启动参数、FileVault、数据卷、opd-unlockd 的版本和进程、其余账户的标记、内核是否提供凭据。
TEXT
}
run_preflight() {
    common
    read_volume_records
    say "  数据卷上的登录记录：$VOLUME_COUNT 条"
    if provided; then say "  内核提供账户凭据。"; else say "  内核不提供账户凭据（启动参数有 aks-fv=0，或内核不含这些接口）。"; fi
}

plan_backup() { cat <<TEXT
把 /private/var/db/dslocal、/Library/Keychains 和各账户的 ~/Library/Keychains 复制到 $STATE/backup-<时间>，
只有 root 能读，不离开平板。记录其余账户的 AuthenticationAuthority 和自动登录账户，之后每一步都和它比较。
不备份 /etc/kcpassword。数据卷上的登录记录不在 dslocal 里，恢复 dslocal 不会恢复或删除它。
TEXT
}
run_backup() {
    local target user home need free
    common
    if user_exists "$TEST_USER"; then need_test_user; fi
    target="$STATE/backup-$(date +%Y%m%d-%H%M%S)"
    mkdir "$target" || stop "不能创建 ${target}。"
    need=$(du -sk /private/var/db/dslocal /Library/Keychains | awk '{n += $1} END {print n}')
    free=$(df -k "$STATE" | awk 'NR == 2 {print $4}')
    [ "$free" -gt $((need * 2 + 1048576)) ] || stop "可用空间不足。"
    ditto /private/var/db/dslocal "$target/dslocal" && diff -rq /private/var/db/dslocal "$target/dslocal" >/dev/null ||
        stop "dslocal 没有完整复制。经 SSH 运行时，给 SSH 打开「完全磁盘访问权限」。"
    ditto /Library/Keychains "$target/Keychains-system" || stop "系统钥匙串没有完整复制。"
    for user in $(other_users); do
        [ -f "$target/dslocal/nodes/Default/users/$user.plist" ] || stop "备份里没有账户 ${user}。"
        home=$(dscl . -read "/Users/$user" NFSHomeDirectory | awk '{print $2}')
        [ -d "$home/Library/Keychains" ] || continue
        ditto "$home/Library/Keychains" "$target/Keychains-$user" || stop "$user 的钥匙串没有完整复制。"
    done
    others_snapshot >"$STATE/others" || stop "写不了 ${STATE}。"
    printf '%s\n' "$target" >"$STATE/backup.ok"
    sync
    ok "备份在 $target"
}

plan_create() { cat <<TEXT
要求：已备份、内核提供凭据、数据卷上没有任何登录记录、没有名为 $TEST_USER 的账户。
生成随机密码（$STATE/password），新建管理员 ${TEST_USER}，确认它取得凭据，然后核对正确、错误和空密码。
TEXT
}
run_create() {
    local mark
    common; need_backup; need_provided
    user_exists "$TEST_USER" && stop "已经有账户 ${TEST_USER}。"
    read_volume_records
    [ "$VOLUME_COUNT" = 0 ] || stop "数据卷上已经有登录记录，新账户不会自动取得第一个凭据。"
    mark="aks-fv-check-$(openssl rand -hex 6)"
    printf '%s\n' "$mark" >"$STATE/mark"
    rm -f "${STATE:?}/password.next"
    new_secret "$STATE/password"
    boot_session >"$STATE/boot"
    sync
    ANSWER_SHOW=1 answer '(User password|Enter password for [^\r\n]*) *:' "$STATE/password" -- \
        /usr/sbin/sysadminctl -addUser "$TEST_USER" -fullName "$mark" -admin -password -
    need_test_user
    check_others_unchanged
    if ! token_enabled "$TEST_USER"; then
        say "  还没有凭据，用正确密码登录一次再看。"
        authenticate "$STATE/password" nolog
    fi
    need_active
    read_volume_records
    volume_record "$TEST_UUID" || stop "数据卷上没有 $TEST_USER 的登录记录。"
    ok "$TEST_USER 取得了凭据"
    check_passwords log
    check_others_unchanged
}

plan_verify() { echo "核对 $TEST_USER 的正确、错误和空密码，并从 opendirectoryd 的日志确认凭据参与了核对。"; }
run_verify() { ready_for_passwords; check_passwords log; check_others_unchanged; }

plan_change_password() { cat <<TEXT
用 $TEST_USER 自己的身份把密码改成新的随机密码。新密码先写入 $STATE/password.next 再改，中途断电后下一步会判断哪个有效。
确认新密码通过、旧密码被拒绝。
TEXT
}
run_change_password() {
    ready_for_passwords
    new_secret "$STATE/password.next"; sync
    change_to_next
    check_others_unchanged
}

plan_set_password() { cat <<TEXT
同 change-password，新密码由你在终端里输入两次（不回显，8 到 128 个可见 ASCII 字符）。
测试「仍要打开」等弹窗时要手工输入 $TEST_USER 的密码，用这一步设置一个你知道的。不要用主账户的密码。
TEXT
}
run_set_password() {
    local one two
    [ -t 0 ] || stop "需要在终端里运行。"
    ready_for_passwords
    IFS= read -rsp "  新密码：" one; echo
    IFS= read -rsp "  再输一次：" two; echo
    [ "$one" = "$two" ] || stop "两次输入不同。"
    usable_password "$one" || stop "密码要有 8 到 128 个可见 ASCII 字符，不含空格。"
    printf '%s\n' "$one" >"$STATE/password.next"; sync
    one=; two=
    change_to_next
    check_others_unchanged
}

plan_lockout() { cat <<TEXT
对 $TEST_USER 连续输错 10 次，第 10 次后开始 30 秒的等待。确认等待期间正确密码也被拒绝，65 秒后通过。
TEXT
}
run_lockout() {
    local n
    ready_for_passwords
    must_pass "$STATE/password" "正确密码" log
    new_secret "$STATE/wrong"
    for n in 1 2 3 4 5 6 7 8 9; do must_fail "$STATE/wrong" "第 $n 次错误密码" log; done
    # The delay starts here, and reading the log can take longer than the delay: check the right password first.
    must_fail "$STATE/wrong" "第 10 次错误密码" nolog
    authenticate "$STATE/password" log
    [ "$AUTH_RC" != 0 ] || stop "正确密码通过了：等待没有生效，或者核对前已经过了 30 秒。"
    [ "$AUTH_LOG" = locked ] || stop "正确密码被拒绝，但日志没有说明在等待（${AUTH_LOG}）。"
    ok "等待期间正确密码被拒绝"
    # If one check counted more than once, the tenth wrong password falls into a second delay, which is 60 seconds.
    sleep 65
    must_pass "$STATE/password" "等待结束后的正确密码" log
    check_others_unchanged
}

need_reboot() { [ "$(boot_session)" != "$(cat "$STATE/boot" 2>/dev/null)" ] || stop "新建账户之后还没有重启。"; ok "已经重启过"; }

plan_after_reboot() { echo "确认新建账户之后重启过，再做一次 verify。"; }
run_after_reboot() { ready_for_passwords; need_reboot; check_passwords log; check_others_unchanged; }

plan_rollback_check() { cat <<TEXT
先加上 aks-fv=0 重启。确认内核不提供凭据，opd-unlockd 在约 2 分钟内给 $TEST_USER 加上了 ${TAG}，
它能用当前密码登录、错误密码被拒绝，其余账户不变。
TEXT
}
run_rollback_check() {
    local n
    common; need_backup; need_test_user; need_reboot
    provided && stop "内核仍然提供凭据。加上 aks-fv=0 重启后再来。"
    ok "内核不提供账户凭据"
    for n in 1 2 3 4 5 6 7 8 9 10 11 12 13; do
        has_tag "$(authority "$TEST_USER")" && break
        sleep 10
    done
    has_tag "$(authority "$TEST_USER")" || stop "opd-unlockd 没有加标记。手动执行：sudo dscl . -append /Users/$TEST_USER AuthenticationAuthority '$TAG'"
    ok "$TEST_USER 带有标记"
    settle_password
    check_passwords nolog
    check_others_unchanged
}

plan_untag() { cat <<TEXT
回退演练后去掉 aks-fv=0 重启，再运行这一步：只去掉 $TEST_USER 的 ${TAG}，确认它的凭据重新生效。
TEXT
}
run_untag() {
    common; need_backup; need_provided; need_test_user
    [ "$(credential_state "$(authority "$TEST_USER")")" = disabled ] || stop "$TEST_USER 没有被标记停用的凭据。"
    read_volume_records
    volume_record "$TEST_UUID" || stop "数据卷上没有 $TEST_USER 的登录记录，去掉标记也不能用。"
    dscl . -delete "/Users/$TEST_USER" AuthenticationAuthority "$TAG" || stop "没有去掉标记。"
    need_active
    settle_password
    check_passwords log
    check_others_unchanged
}

plan_demote() { echo "取消 $TEST_USER 的管理员权限，保留账户和凭据。要求另有管理员。"; }
run_demote() {
    local user admins=0
    common; need_backup; need_test_user
    for user in $(other_users); do
        dseditgroup -o checkmember -m "$user" admin >/dev/null 2>&1 && admins=$((admins + 1))
    done
    [ "$admins" -gt 0 ] || stop "没有别的管理员。"
    dseditgroup -o edit -d "$TEST_USER" -t user admin || stop "没有取消管理员权限。"
    dseditgroup -o checkmember -m "$TEST_USER" admin >/dev/null 2>&1 && stop "$TEST_USER 仍是管理员。"
    ok "$TEST_USER 不再是管理员"
    check_others_unchanged
}

plan_delete() { cat <<TEXT
删除 $TEST_USER 和它的个人文件夹，以及脚本保存的密码。只在下面的情况执行：
它没有凭据；或者内核提供凭据、它的凭据有效，并且另有账户的凭据有效（它不是最后一个安全凭据账户）。
否则停下：删除带标记的账户会在数据卷上留下无主的登录记录，以后别的账户就不能自动取得凭据。
TEXT
}
run_delete() {
    local user others=0 record=no kernel=no verdict
    common; need_backup; need_test_user
    read_volume_records
    volume_record "$TEST_UUID" && record=yes
    provided && kernel=yes
    for user in $(other_users); do
        [ "$(credential_state "$(authority "$user")")" = active ] && token_enabled "$user" && others=$((others + 1))
    done
    verdict=$(delete_verdict "$(credential_state "$(authority "$TEST_USER")")" "$record" "$kernel" "$others")
    case $verdict in
        ok) ;;
        kernel) stop "$TEST_USER 有凭据，而内核不提供这些接口。去掉 aks-fv=0 重启后再来。" ;;
        tagged) stop "$TEST_USER 的凭据没有生效，但数据卷上可能有它的登录记录。带有标记时先运行 untag。" ;;
        last)   stop "$TEST_USER 是最后一个安全凭据账户，不能删除。保留它，可以运行 demote。" ;;
        *)      stop "不能判断能否删除。" ;;
    esac
    sysadminctl -deleteUser "$TEST_USER" 2>&1
    user_exists "$TEST_USER" && stop "$TEST_USER 仍然存在。"
    ok "$TEST_USER 已删除"
    rm -f "${STATE:?}/password" "${STATE:?}/password.next" "${STATE:?}/wrong" "${STATE:?}/old" "${STATE:?}/mark" "${STATE:?}/boot"
    ok "保存的密码已删除。备份还在 $(cat "$STATE/backup.ok")，不需要时自行删除。"
    check_others_unchanged
    read_volume_records
    volume_record "$TEST_UUID" && stop "数据卷上还有 $TEST_USER 的登录记录。"
    return 0
}

usage() {
    say "用法：aks-fv-check.sh 步骤 [--run]"
    say "不加 --run 只打印这一步将要做的事。步骤：$STEPS"
}

main() {
    local step=${1:-} run=0 name function
    [ $# -le 2 ] || { usage; exit 2; }
    case ${2:-} in '') ;; --run) run=1 ;; *) usage; exit 2 ;; esac
    for name in $STEPS; do
        [ "$name" = "$step" ] || continue
        function=$(printf '%s' "$step" | tr - _)
        say "== $step"
        "plan_$function"
        if [ "$run" = 0 ]; then say "（只打印，没有执行。加 --run 执行。）"; return 0; fi
        case $- in *x*) stop "不要用 bash -x 运行，密码会出现在输出里。" ;; esac
        [ "$(id -u)" = 0 ] || stop "需要用 sudo 运行。"
        PATH=/usr/bin:/bin:/usr/sbin:/sbin
        export PATH
        cd / || exit 1
        [ ! -L "$STATE" ] || stop "$STATE 是符号链接。"
        if [ "$step" != preflight ]; then
            mkdir -p "$STATE" && chown root:wheel "$STATE" && chmod 700 "$STATE" || stop "不能准备 ${STATE}。"
        fi
        "run_$function"
        say "== $step 完成"
        return 0
    done
    usage
    exit 2
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then main "$@"; fi
