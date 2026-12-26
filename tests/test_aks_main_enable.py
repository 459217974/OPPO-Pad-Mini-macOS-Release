# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Check the decisions of tools/tablet/aks-main-enable.sh. The script is only sourced: no step of it touches the system."""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/tablet/aks-main-enable.sh"


def bash(code, *args):
    # "$0" must differ from the script, which runs a step when it is the program itself.
    return subprocess.run(["/bin/bash", "-c", f'script=$1; shift; . "$script"; {code}', "sourced", str(SCRIPT), *args],
                          capture_output=True, text=True, timeout=60)


class Decisions(unittest.TestCase):
    def ask(self, function, *args):
        result = bash(f'{function} "$@"', *args)
        self.assertEqual((result.returncode, result.stderr), (0, ""), result)
        return result.stdout.strip()

    def test_main_user_follows_opd_unlockd(self):
        self.assertEqual(self.ask("pick_main_user", "caoda", "yes", "first"), "caoda")
        self.assertEqual(self.ask("pick_main_user", "gone", "no", "first"), "first")
        self.assertEqual(self.ask("pick_main_user", "", "no", "first"), "first")

    def test_next_step(self):
        # kernel fv count fvrec main maintag mainrec
        for args, step in (
            (("no", "disabled", "1", "yes", "none", "yes", "no"), "kernel"),
            # The grant way. fvtest holds the only record, tagged; the main account is tagged.
            (("yes", "disabled", "1", "yes", "none", "yes", "no"), "untag-fvtest"),
            (("yes", "active", "1", "yes", "none", "yes", "no"), "set-password"),
            (("yes", "active", "1", "yes", "none", "no", "no"), "grant"),
            (("yes", "active", "2", "yes", "none", "no", "no"), "blocked"),
            (("yes", "active", "1", "yes", "active", "no", "yes"), "finish"),
            # The retire way.
            (("yes", "none", "0", "no", "none", "yes", "no"), "retire-fvtest"),
            (("yes", "disabled", "0", "no", "none", "yes", "no"), "retire-fvtest"),
            (("yes", "disabled", "2", "yes", "none", "yes", "no"), "blocked"),
            (("yes", "disabled", "1", "no", "none", "yes", "no"), "blocked"),
            # fvtest deleted and its record not purged yet: purge again (or restore-fvtest).
            (("yes", "absent", "1", "yes", "none", "yes", "no"), "retire-fvtest"),
            (("yes", "absent", "1", "no", "none", "yes", "no"), "blocked"),
            (("yes", "absent", "0", "no", "none", "yes", "no"), "untag-main"),
            (("yes", "absent", "0", "no", "none", "no", "no"), "login"),
            (("yes", "absent", "1", "no", "active", "no", "yes"), "done"),
            (("yes", "disabled", "2", "yes", "active", "no", "yes"), "finish"),
            (("yes", "absent", "1", "no", "disabled", "yes", "yes"), "untag-main"),
            (("yes", "absent", "0", "no", "active", "no", "no"), "broken"),
            (("yes", "absent", "1", "no", "none", "yes", "yes"), "broken"),
        ):
            self.assertEqual(self.ask("next_step", *args), step, args)

    def test_retire_ready(self):
        # fv count fvrec main maintag mainrec
        for args, ready in (
            (("disabled", "1", "yes", "none", "yes", "no"), "yes"),
            (("absent", "1", "yes", "none", "yes", "no"), "yes"),
            (("absent", "0", "no", "none", "yes", "no"), "yes"),
            (("active", "1", "yes", "none", "yes", "no"), "no"),
            (("disabled", "1", "yes", "none", "no", "no"), "no"),
            (("disabled", "2", "yes", "none", "yes", "no"), "no"),
            (("disabled", "1", "no", "none", "yes", "no"), "no"),
            (("disabled", "1", "yes", "disabled", "yes", "yes"), "no"),
        ):
            self.assertEqual(self.ask("retire_ready", *args), ready, args)


TOML = """[boot]
default = "macos-next"

[[entry]]
id = "macos-stable"
type = "xnu"
args = "cpus=8 aks=1 acm_fastsim=1 autologin=1"

[[entry]]
id = "macos-next"
type = "xnu"
args = "cpus=8 aks-fv=1 aks=1 acm_fastsim=1"

[[entry]]
id = "opd-android"
args = "aks-fv=1"
"""


class BootArguments(unittest.TestCase):
    def edit(self, mode, text):
        return subprocess.run(["/bin/bash", "-c", f'. "$1"; toml_fv0 {mode}', "sourced", str(SCRIPT)],
                              input=text, capture_output=True, text=True, timeout=60)

    def test_add_touches_only_the_macos_entries(self):
        result = self.edit("add", TOML)
        self.assertEqual(result.returncode, 0, result)
        self.assertIn('args = "cpus=8 aks=1 acm_fastsim=1 autologin=1 aks-fv=0"', result.stdout)
        self.assertIn('args = "cpus=8 aks=1 acm_fastsim=1 aks-fv=0"', result.stdout)
        self.assertIn('args = "aks-fv=1"', result.stdout)
        self.assertEqual(len(result.stdout.splitlines()), len(TOML.splitlines()))

    def test_add_twice_and_delete_come_back(self):
        once = self.edit("add", TOML).stdout
        self.assertEqual(self.edit("add", once).stdout, once)
        back = self.edit("del", once).stdout
        self.assertIn('args = "cpus=8 aks=1 acm_fastsim=1 autologin=1"', back)
        self.assertNotIn("aks-fv=0", back)

    def test_too_long_fails(self):
        long_toml = TOML.replace("autologin=1", "x=" + "a" * 1010)
        self.assertEqual(self.edit("add", long_toml).returncode, 9)
        fits = TOML.replace("autologin=1", "x=" + "a" * (1019 - len("cpus=8 aks=1 acm_fastsim=1 x= aks-fv=0")))
        self.assertEqual(self.edit("add", fits).returncode, 0)


# Every command that touches the system is replaced; calls are printed as "call ...".
STUBS = r"""
MAIN_STATE=$1/main; FV_STATE=$1/fv; DSLOCAL_USERS=$1/users; mkdir -p "$MAIN_STATE" "$FV_STATE" "$DSLOCAL_USERS"
echo mark-1 >"$FV_STATE/mark"; echo secret-hash >"$DSLOCAL_USERS/fvtest.plist"; HOMEDIR=$1/home; mkdir -p "$HOMEDIR"
check_system() { :; }; check_unlockd() { :; }; need_provided() { :; }; need_main_backup() { :; }; check_other_admins() { :; }
FV_ALIVE=yes; echo 1 >"$1/records"; RECORDS=$1/records; PURGE_CLEARS=yes; DELETE_OK=yes
read_state() {
    MAIN=caoda; MAIN_UUID=M; MAIN_AUTH=";ShadowHash;x ;DisabledTags;SecureToken"; FV_UUID=F
    if [ "$FV_ALIVE" = yes ]; then FV_STATE_NOW=disabled; else FV_STATE_NOW=absent; fi
    NEXT=untag-fvtest; RETIRE=yes
}
read_volume_records() { VOLUME_COUNT=$(cat "$RECORDS"); }
user_exists() { [ "$1" = fvtest ] && [ "$FV_ALIVE" = yes ]; }
is_admin() { [ "$1" = fvtest ] && [ "$FV_ALIVE" = yes ]; }
ditto() { echo "call ditto $*"; command cp "$1" "$2"; }
dseditgroup() { echo "call dseditgroup $*"; }
mv() { echo "call mv $*"; }
# Runs in a command substitution, like the real call: the records live in a file.
purge_orphans() { echo "call purge"; [ "$PURGE_CLEARS" = no ] || echo 0 >"$RECORDS"; }
dscl() {
    case "$*" in
        ". -read /Users/fvtest RealName") echo "RealName: mark-1" ;;
        ". -read /Users/fvtest NFSHomeDirectory") echo "NFSHomeDirectory: $HOMEDIR" ;;
        ". -delete /Users/fvtest") echo "call dscl delete"; [ "$DELETE_OK" = yes ] && FV_ALIVE=no; [ "$DELETE_OK" = yes ] ;;
        *) echo "unexpected dscl $*"; return 1 ;;
    esac
}
"""


class Steps(unittest.TestCase):
    def retire(self, settings=""):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        result = bash(STUBS + settings + "\nstep_retire_fvtest", folder.name)
        return result, Path(folder.name) / "main"

    def calls(self, result):
        return [line.strip()[5:] for line in result.stdout.splitlines() if line.strip().startswith("call ")]

    def test_retire_saves_then_deletes_then_purges(self):
        result, state = self.retire()
        self.assertEqual(result.returncode, 0, result)
        calls = self.calls(result)
        self.assertTrue(calls[0].startswith("ditto ") and calls[0].endswith("main/fvtest.plist"), calls)
        self.assertEqual(calls[1:3], ["dseditgroup -o edit -d fvtest -t user admin", "dscl delete"])
        self.assertRegex(calls[3], r"^mv \S+/home \S+/main/fvtest-home$")
        self.assertEqual(calls[4], "purge")
        self.assertEqual((state / "fvtest.uuid").read_text(), "F\n")
        self.assertEqual((state / "fvtest.admin").read_text(), "yes\n")
        self.assertNotIn("secret-hash", result.stdout + result.stderr)

    def test_a_refused_delete_changes_nothing(self):
        result, state = self.retire("DELETE_OK=no")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("dseditgroup -o edit -a fvtest -t user admin", self.calls(result))
        self.assertNotIn("purge", self.calls(result))
        self.assertEqual(sorted(p.name for p in state.iterdir()), [])

    def test_a_record_left_behind_points_to_restore(self):
        result, state = self.retire("PURGE_CLEARS=no")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("restore-fvtest", result.stderr)
        self.assertTrue((state / "fvtest.plist").exists())

    def test_retire_resumes_after_fvtest_is_gone(self):
        result, _ = self.retire("FV_ALIVE=no")
        self.assertEqual((result.returncode, self.calls(result)), (0, ["purge"]), result)

    def test_a_refused_delete_with_admin_not_restored_says_so(self):
        result, _ = self.retire("DELETE_OK=no; dseditgroup() { echo \"call dseditgroup $*\"; [ \"$3\" = -d ]; }")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("没有恢复", result.stderr)

    def test_retire_needs_its_own_conditions(self):
        result, _ = self.retire("RETIRE=no; read_state() { MAIN=caoda; FV_STATE_NOW=active; NEXT=set-password; RETIRE=no; }")
        self.assertEqual((result.returncode, self.calls(result)), (1, []), result)

    def confirm(self, next_step):
        with tempfile.TemporaryDirectory() as folder:
            code = STUBS + ('echo B >"$MAIN_STATE/untag-boot"; boot_session() { echo B; }; sysctl() { echo "{ sec = 1 }"; }; '
                            f'log() {{ :; }}; read_state() {{ MAIN=caoda; MAIN_UUID=M; NEXT={next_step}; VOLUME_COUNT=2; }}; '
                            'token_enabled() { true; }; step_confirm_main')
            return bash(code, folder)

    def test_confirm_waits_for_a_restart_only_without_the_credential(self):
        result = self.confirm("login")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("重启", result.stderr)
        result = self.confirm("finish")
        self.assertEqual(result.returncode, 0, result)

    def test_grant_prints_and_runs_nothing(self):
        with tempfile.TemporaryDirectory() as folder:
            code = STUBS + ('read_state() { MAIN=caoda; NEXT=grant; }; token_enabled() { true; }; '
                            'sysadminctl() { echo "call sysadminctl"; }; step_grant_main')
            result = bash(code, folder)
            self.assertEqual(result.returncode, 0, result)
            self.assertNotIn("call ", result.stdout)
            self.assertIn("sysadminctl -secureTokenOn caoda -password - -adminUser fvtest -adminPassword -", result.stdout)

    def restore_main(self, accepts):
        with tempfile.TemporaryDirectory() as folder:
            code = (f'ACCEPTS={accepts}; TAGGED=no; main_user() {{ echo caoda; }}; user_exists() {{ true; }}; '
                    'read_state() { echo "call read_state"; exit 3; }; '
                    'authority() { if [ "$TAGGED" = yes ]; then echo ";ShadowHash;x $TAG"; else echo ";ShadowHash;x ;SecureToken;M"; fi; }; '
                    'dscl() { echo "call dscl $*"; [ "$ACCEPTS" = yes ] && TAGGED=yes; [ "$ACCEPTS" = yes ]; }; step_restore_main')
            return bash(code, folder)

    def test_restore_main_only_adds_the_tag(self):
        result = self.restore_main("yes")
        self.assertEqual(result.returncode, 0, result)
        self.assertNotIn("read_state", result.stdout)
        self.assertIn("call dscl . -append /Users/caoda AuthenticationAuthority ;DisabledTags;SecureToken", result.stdout)

    def test_a_refused_tag_points_to_rollback(self):
        result = self.restore_main("no")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("rollback-fv", result.stderr)

    def test_preflight_leaves_no_folder(self):
        with tempfile.TemporaryDirectory() as folder:
            state = Path(folder) / "state"
            code = 'MAIN_STATE=$1; id() { echo 0; }; step_preflight() { echo checked; }; main_enable preflight --run'
            result = bash(code, str(state))
            self.assertEqual((result.returncode, "checked" in result.stdout, state.exists()), (0, True, False), result)


class Source(unittest.TestCase):
    def test_what_the_script_must_not_do(self):
        # Text the script prints (cat <<TEXT) is left out; it must not run commands either. Quoted here-documents feed
        # an interpreter and count as code.
        code, printed, end = [], [], None
        for line in SCRIPT.read_text().splitlines():
            if end is not None:
                if line == end:
                    end = None
                else:
                    printed.append(line)
                continue
            if re.search(r"<<\w", line):
                self.assertRegex(line, r"\bcat <<TEXT\s*$", "unquoted here-documents are only printed")
                end = "TEXT"
            if not line.lstrip().startswith("#"):
                code.append(line)
        for line in printed:
            self.assertNotRegex(line, r"\$\(|`", "printed text must not run commands")
        for line in code:
            if re.search(r"\brm\b", line):
                self.assertNotRegex(line, r"\$(?!\{(MAIN_STATE|FV_STATE):\?\})", "every removal must fail on an empty name")
            self.assertNotRegex(line, r"(^|[\s;&|/])(pkill|killall|kill|reboot|shutdown|nvram)(\s|$)|sysadminctl\s+-secureToken"
                                      r"|set -x|defaults write|bootargs|authonly [^$]")
            if "kcpassword" in line:
                self.assertNotRegex(line, r"[>|]|\b(cp|mv|rm|ditto|tee)\b")
            self.assertNotRegex(line, r"(?<!\w)-(admin)?[pP]assword\b")
        # The only lines that name the saved fvtest password delete it.
        for line in code:
            if "/password" in line:
                self.assertRegex(line, r"^\s*rm -f ")

    def test_every_step_has_a_plan_and_an_action(self):
        text = SCRIPT.read_text()
        for step in re.search(r'^MAIN_STEPS="(.*)"$', text, re.M)[1].split():
            for kind in ("explain", "step"):
                self.assertIn(f"\n{kind}_{step.replace('-', '_')}() {{", text)


if __name__ == "__main__":
    unittest.main()
