#!/usr/bin/env bash
# Public-repo check: fails when files, commit messages or PR text would leak
# chat links, session trailers, personal paths, or files that should never be
# committed (logs, crash dumps, certificates, keys).
#
# Usage:
#   check-public.sh files [PATH...]       check these files (default: every tracked file)
#   check-public.sh staged                check the files staged for commit
#   check-public.sh commits <git range>   check the messages of commits in a range
#   check-public.sh message <file>        check one commit message file
#   check-public.sh text <file>           check any text (e.g. a PR body saved to a file)
#
# The patterns are written so they do not match this script itself.
set -u

# Text that must not appear anywhere in the public repo (extended regex).
TEXT_PATTERNS=(
  'claude[.]ai/'                          # links to Claude chats, projects, artifacts
  'Claude-Sessio[n]:'                     # session commit trailer
  'session_01[0-9A-Za-z]{10,}'            # Claude session ids
  '(cmsg|chan)_01[0-9A-Za-z]{10,}'        # project thread / channel ids
  '[A-Za-z]:\\+Users\\+[A-Za-z0-9._-]{2,}'  # Windows home folders
  '/home/[a-z][a-z0-9_-]*/'               # Linux home folders
  '[A-Za-z0-9._%+-]+@(gmail|outlook|hotmail|yahoo|icloud|proton(mail)?)[.](com|me)'  # personal mail
)

# Lines matching this are allowed even if a pattern above hits (placeholders).
ALLOW='Users\\+(Public|Default|USERNAME|YourName|you|user|name)([^A-Za-z0-9._-]|$)|/home/(user|runner|you|name)/'

# File names that must never be committed (extended regex, matched on the path).
BAD_FILES='\.(log|dmp|mdmp|pfx|p12|pem|key|snk|fos|ess|env)$|(^|/)\.env(\..*)?$|(^|/)(Fallout4Prefs|Fallout4Custom|Fallout4)\.ini$|(^|/)(plugins|loadorder|load_order)\.txt$|(^|/)WastelandParty-[^/]*report[^/]*\.zip$|(^|/)debug-latest\.txt$|(^|/)id_(rsa|ed25519|ecdsa)$'

fail=0
report() { echo "::error::$1"; fail=1; }

scan_text() {  # $1 = label, stdin = text
  local label=$1 text pat hits
  text=$(cat)
  for pat in "${TEXT_PATTERNS[@]}"; do
    hits=$(printf '%s\n' "$text" | grep -nE -- "$pat" | grep -vE -- "$ALLOW" | head -5)
    if [ -n "$hits" ]; then
      while IFS= read -r h; do report "$label: line ${h%%:*} matches /$pat/"; done <<< "$hits"
    fi
  done
}

scan_file() {
  local f=$1
  if printf '%s\n' "$f" | grep -qE -- "$BAD_FILES"; then
    report "$f: this kind of file must not be committed (log, dump, key, certificate, save, user INI or report)"
  fi
  [ -f "$f" ] || return 0
  grep -Iq . "$f" 2>/dev/null || return 0   # skip binary and empty files
  scan_text "$f" < "$f"
}

mode=${1:-files}; shift || true
case "$mode" in
  files)
    if [ $# -gt 0 ]; then for f in "$@"; do scan_file "$f"; done
    else while IFS= read -r -d '' f; do scan_file "$f"; done < <(git ls-files -z); fi ;;
  staged)
    while IFS= read -r -d '' f; do
      if printf '%s\n' "$f" | grep -qE -- "$BAD_FILES"; then
        report "$f: this kind of file must not be committed"
      fi
      git show ":$f" 2>/dev/null | grep -Iq . || continue
      scan_text "$f (staged)" < <(git show ":$f")
    done < <(git diff --cached --name-only --diff-filter=ACMR -z) ;;
  commits)
    range=${1:?commit range required}
    for c in $(git rev-list "$range"); do
      scan_text "commit $(git rev-parse --short "$c") message" < <(git log -1 --format=%B "$c")
    done ;;
  message) scan_text "commit message" < "${1:?file required}" ;;
  text)    scan_text "${2:-text}" < "${1:?file required}" ;;
  *) echo "unknown mode: $mode" >&2; exit 2 ;;
esac

if [ $fail -ne 0 ]; then
  echo
  echo "Public-repo check failed. Remove the lines above (chat links, session ids,"
  echo "personal paths or mail) or the file, then try again. See docs/PUBLIC_REPO.md."
  exit 1
fi
echo "Public-repo check passed ($mode)."
