# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Check the decisions of tools/tablet/aks-fv-check.sh. The script is only sourced: no step of it runs here."""
from __future__ import annotations

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/tablet/aks-fv-check.sh"
HASH = "AuthenticationAuthority: ;ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"
UUID = "0A1B2C3D-0000-4000-8000-00000000ABCD"

# Asks for each prompt given as an argument with echo off, then compares the answers with the lines of the first file.
PROMPTER = """
import getpass, sys
want = open(sys.argv[1]).read().split("\\n")[:-1]
got = [getpass.getpass(p) for p in sys.argv[2:]]
print("said", " ".join(got))
sys.exit(0 if got == want else 7)
"""


def bash(code, *args, text=""):
    # "$0" must differ from the script, which runs a step when it is the program itself.
    return subprocess.run(["/bin/bash", "-c", f'script=$1; shift; . "$script"; {code}', "sourced", str(SCRIPT), *args],
                          input=text, capture_output=True, text=True, timeout=90)


class Decisions(unittest.TestCase):
    def ask(self, function, *args, text=""):
        result = bash(f'{function} "$@"', *args, text=text)
        self.assertEqual(result.stderr, "")
        return result.returncode, result.stdout.strip()

    def test_boot_arguments_take_the_last_whole_name(self):
        args = "aks=1 aks-fv=1 xaks=5 acm_fastsim=0x1 aks-fv=0 *"
        for name, value in (("aks", "1"), ("aks-fv", "0"), ("acm_fastsim", "0x1"), ("aks-keybag", "")):
            self.assertEqual(self.ask("boot_arg", name, args), (0, value))
        self.assertEqual([self.ask("is_one", v)[0] for v in ("1", "0x1", "0", "", "11")], [0, 0, 1, 1, 1])

    def test_credential_state(self):
        tag, token = " ;DisabledTags;SecureToken", " ;SecureToken;"
        for text, state, gains in ((HASH, "none", 0), (HASH + tag, "none", 1), (HASH + token, "active", 1),
                                   (HASH + tag + token, "disabled", 1), ("", "none", 1),
                                   (HASH + "\n" + token.strip() + "\n" + tag.strip(), "disabled", 1)):
            self.assertEqual(self.ask("credential_state", text), (0, state), text)
            self.assertEqual(self.ask("could_gain_credential", text)[0], gains, text)

    def test_the_last_credential_account_is_not_deleted(self):
        for args, verdict in ((("none", "no", "no", "0"), "ok"), (("active", "yes", "yes", "1"), "ok"),
                              (("active", "yes", "yes", "0"), "last"), (("active", "yes", "yes", ""), "last"),
                              (("active", "yes", "no", "1"), "kernel"), (("disabled", "yes", "yes", "1"), "tagged"),
                              (("disabled", "yes", "no", "1"), "kernel"), (("none", "yes", "yes", "1"), "tagged")):
            self.assertEqual(self.ask("delete_verdict", *args), (0, verdict), args)

    def test_log_of_this_account_only(self):
        good = f"opendirectoryd: Successful SecureToken authentication for {UUID} console domain\n"
        bad = f"opendirectoryd: Failed SecureToken authentication for {UUID} other domain: invalid credentials\n"
        wait = f"opendirectoryd: Verifier state for {UUID} other domain: account temporarily locked for 30 seconds\n"
        for text, result in ((good, "success"), (bad, "failed"), (wait + bad, "locked"), ("", "none"),
                             (good.replace(UUID, UUID[::-1]), "none"), (good.lower().replace("s", "S", 1), "none")):
            self.assertEqual(self.ask("auth_result", UUID, text=text), (0, result), text)

    def test_typed_password(self):
        for value, status in (("abcdefgh", 0), ("a!~$\"'\\`[]{}*", 0), ("short", 1), ("has space", 1), ("", 1),
                              ("tab\there1", 1), ("密码密码密码密码", 1), ("x" * 128, 0), ("x" * 129, 1)):
            self.assertEqual(self.ask("usable_password", value)[0], status, value)


@unittest.skipUnless(os.access("/usr/bin/expect", os.X_OK), "needs expect")
class Prompts(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.prompter = self.write("prompter.py", PROMPTER)

    def write(self, name, text):
        path = self.folder / name
        path.write_text(text)
        return str(path)

    def answer(self, want, *prompts, show="0", pairs=()):
        return bash(f'ANSWER_SHOW={show} answer "$@"', *pairs, "--", sys.executable, self.prompter,
                    self.write("want", want), *prompts)

    def test_answers_reach_the_command_and_are_not_shown(self):
        old, new = "-dash $x [y] \\ \"q\" {b", "0123456789abcdef"
        pairs = ("[Oo]ld [Pp]assword:", self.write("old", old + "\n"), "[Nn]ew [Pp]assword:", self.write("new", new + "\n"),
                 "[Nn]ew [Pp]assword:", self.write("new", new + "\n"))
        prompts = ("Old password:", "New password:", "Retype new password:")
        for show in "01":
            result = self.answer(f"{old}\n{new}\n{new}\n", *prompts, show=show, pairs=pairs)
            self.assertEqual(result.returncode, 0, result)
            self.assertNotIn(old, result.stdout + result.stderr)
            self.assertNotIn(new, result.stdout + result.stderr)
            self.assertEqual("said <password> <password> <password>" in result.stdout, show == "1")

    def test_status_of_the_command(self):
        self.assertEqual(self.answer("right\n", "Password: ", pairs=("assword:", self.write("p", "wrong\n"))).returncode, 7)
        self.assertEqual(self.answer("\n", "Password: ", pairs=("assword:", "/dev/null")).returncode, 0)
        self.assertEqual(self.answer("right\n", pairs=("assword:", self.write("p", "right\n"))).returncode, 7)


class Steps(unittest.TestCase):
    """Steps with every command that touches the system replaced."""

    def test_the_right_password_is_tried_as_soon_as_the_delay_starts(self):
        # Reading the log takes as long as the delay or longer, so nothing may read it in between.
        code = """
            STATE=$1; WRONG=0; WAITED=0
            ready_for_passwords() { :; }
            check_others_unchanged() { :; }
            new_secret() { :; }
            sleep() { WAITED=$1; }
            authenticate() {
                echo "${1##*/} $2"
                AUTH_RC=1; AUTH_LOG=none
                if [ "$1" = "$STATE/wrong" ]; then
                    WRONG=$((WRONG + 1)); [ "$2" != log ] || AUTH_LOG=failed
                elif [ "$WRONG" = 10 ] && [ "$WAITED" -lt 61 ]; then AUTH_LOG=locked
                else AUTH_RC=0; AUTH_LOG=success
                fi
            }
            run_lockout"""
        result = bash(code, "/nonexistent")
        self.assertEqual((result.returncode, result.stderr), (0, ""), result)
        calls = [line for line in result.stdout.splitlines() if not line.startswith("  ")]
        self.assertEqual(calls, ["password log"] + ["wrong log"] * 9 + ["wrong nolog", "password log", "password log"])

    def test_a_wrong_password_that_passes_stops_the_script(self):
        for rc, log in ((0, "none"), (0, "failed"), (0, "success"), (1, "success")):
            result = bash(f"authenticate() {{ AUTH_RC={rc}; AUTH_LOG={log}; }}; must_fail file name log; echo went on")
            self.assertEqual((result.returncode, "went on" in result.stdout), (1, False), (rc, log))

    def test_preflight_leaves_no_folder(self):
        with tempfile.TemporaryDirectory() as folder:
            state = Path(folder) / "state"
            code = 'STATE=$1; id() { echo 0; }; run_preflight() { echo checked; }; main preflight --run'
            result = bash(code, str(state))
            self.assertEqual((result.returncode, "checked" in result.stdout, state.exists()), (0, True, False), result)


class Source(unittest.TestCase):
    def test_what_the_script_must_not_do(self):
        text = SCRIPT.read_text()
        code = [line for line in text.splitlines() if not line.lstrip().startswith("#")]
        for line in code:
            if re.search(r"\brm\b", line):
                self.assertNotRegex(line, r"\$(?!\{STATE:\?\})", "every removal must fail on an empty directory name")
            self.assertNotRegex(line, r"(^|[\s;&|/])(pkill|killall|kill|reboot|shutdown|nvram)(\s|$)|set -x|autologin set|defaults write")
        self.assertEqual([line for line in code if "kcpassword" in line], ["不备份 /etc/kcpassword。数据卷上的登录记录不在 dslocal 里，恢复 dslocal 不会恢复或删除它。"])
        # A password as an argument could be read by every process.
        for option in re.findall(r"\s-(?:admin)?[pP]assword (\S+)", "\n".join(code)):
            self.assertEqual(option, "-")

    def test_every_step_has_a_plan_and_an_action(self):
        text = SCRIPT.read_text()
        for step in re.search(r'^STEPS="(.*)"$', text, re.M)[1].split():
            for kind in ("plan", "run"):
                self.assertIn(f"\n{kind}_{step.replace('-', '_')}() {{", text)


if __name__ == "__main__":
    unittest.main()
