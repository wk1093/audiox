#!/usr/bin/env bash
set -euo pipefail

label="${1:?test label required}"
shift

if [ -t 1 ]; then
    C_PASS=$'\033[32m'
    C_FAIL=$'\033[31m'
    C_RESET=$'\033[0m'
else
    C_PASS=''
    C_FAIL=''
    C_RESET=''
fi

log="$(mktemp)"
trap 'rm -f "$log"' EXIT

if "$@" </dev/null >"$log" 2>&1; then
    printf '  %sPASS%s  %s\n' "$C_PASS" "$C_RESET" "$label"
else
    rc=$?
    printf '  %sFAIL%s  %s (exit %d)\n' "$C_FAIL" "$C_RESET" "$label" "$rc" >&2
    cat "$log" >&2
    exit "$rc"
fi
