#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Signing identity for every build in this tree that signs with a certificate (the tools/tablet builds,
# scripts/package_companions.sh, and scripts/companion_freshness.py through this file). Source it and call
#
#   opd_codesign_identity <repo root>
#
# On success it sets SIGN_ID (the argument for codesign --sign), SIGN_NAME (the identity's name, for messages) and
# SIGN_DESC (where the identity came from):
#   1. OPD_CODESIGN_ID when set, used as given ("-" is ad-hoc, otherwise a SHA-1 or identity name);
#   2. otherwise the SHA-1 of the first "Developer ID Application" identity, as `security find-identity -v` lists them,
#      whose name ends in " (<team>)", <team> being expectedTeamID in tools/tablet/OPDUpdater/OPDUpdaterCore.swift,
#      the only team opd-updater installs kits from. The SHA-1 stays unambiguous when a renewed certificate of the team
#      has the same name as the old one.
# An identity of another team is never chosen. Without an identity of that team, or when expectedTeamID cannot be read,
# it prints an error naming OPD_CODESIGN_ID to stderr and returns 1; callers stop there.
#
# "Apple Development" identities are not chosen either: the name `security find-identity` lists for them ends in the
# developer's own ID, not the team ID, and their designated requirement names the certificate instead of the team, so
# a TCC grant given to one build does not carry over to a Developer ID build. Pass one in OPD_CODESIGN_ID to use it.

# Prints the team of `public static let expectedTeamID[: String] = "<10 characters>"`, ignoring lines that start with
# "//". Prints nothing unless exactly one such value is found.
opd_codesign_team() {
  local teams
  teams="$(sed -nE 's/^[[:space:]]*([a-z]+[[:space:]]+)*static[[:space:]]+let[[:space:]]+expectedTeamID[[:space:]]*(:[[:space:]]*String[[:space:]]*)?=[[:space:]]*"([A-Z0-9]{10})"[[:space:]]*(\/\/.*)?$/\3/p' \
    "$1/tools/tablet/OPDUpdater/OPDUpdaterCore.swift" 2>/dev/null | awk '!seen[$0]++' || true)"
  if [[ -n "$teams" && "$teams" != *$'\n'* ]]; then
    printf '%s\n' "$teams"
  fi
}

opd_codesign_identity() {
  local repo_root="$1" team identities found
  SIGN_ID="${OPD_CODESIGN_ID:-}"
  SIGN_NAME="$SIGN_ID"
  SIGN_DESC="OPD_CODESIGN_ID"
  if [[ -n "$SIGN_ID" ]]; then
    return 0
  fi
  team="$(opd_codesign_team "$repo_root")"
  if [[ -z "$team" ]]; then
    echo "ERROR: cannot read one expectedTeamID from $repo_root/tools/tablet/OPDUpdater/OPDUpdaterCore.swift, so the" \
      "signing team is unknown. Set OPD_CODESIGN_ID to the identity to sign with." >&2
    return 1
  fi
  identities="$(security find-identity -v -p codesigning 2>/dev/null || true)"
  # Lines look like `  1) <40 hex SHA-1> "<name>"`; the name runs from the first to the last quote.
  found="$(awk -v suffix=" ($team)" '
    {
      hash = $2
      q = index($0, "\"")
      if ($1 !~ /^[0-9]+\)$/ || length(hash) != 40 || hash !~ /^[0-9A-Fa-f]+$/ || q == 0) next
      name = substr($0, q + 1)
      sub(/[[:space:]]+$/, "", name)
      if (substr(name, length(name)) != "\"") next
      name = substr(name, 1, length(name) - 1)
      if (index(name, "Developer ID Application: ") == 1 && length(name) > length(suffix) &&
          substr(name, length(name) - length(suffix) + 1) == suffix) { print hash " " name; exit }
    }' <<<"$identities")"
  if [[ -z "$found" ]]; then
    SIGN_ID=""
    SIGN_NAME=""
    {
      echo "ERROR: no \"Developer ID Application\" signing identity of team $team in the keychain."
      echo "       Builds in this tree sign only with team $team (expectedTeamID in"
      echo "       tools/tablet/OPDUpdater/OPDUpdaterCore.swift); identities of other teams are not used."
      echo "       Import that team's Developer ID Application certificate, or set OPD_CODESIGN_ID to the identity"
      echo "       to sign with (\"-\" for an ad-hoc build, which opd-updater does not install)."
    } >&2
    return 1
  fi
  SIGN_ID="${found%% *}"
  SIGN_NAME="${found#* }"
  SIGN_DESC="$SIGN_NAME"
}
