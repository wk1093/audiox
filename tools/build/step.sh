#!/usr/bin/env bash
set -euo pipefail

mode="${1:-}"
if [ -t 1 ]; then
    C_DIM=$'\033[36m'
    C_BOLD=$'\033[1m'
    C_RESET=$'\033[0m'
else
    C_DIM=''
    C_BOLD=''
    C_RESET=''
fi

case "$mode" in
    count)
        counter_file="$2"
        total="$3"
        label="$4"
        target="$5"
        mkdir -p "$(dirname "$counter_file")"
        n=$(
            {
                flock -x 9
                cur=0
                if [ -f "$counter_file" ]; then
                    cur="$(cat "$counter_file" 2>/dev/null || echo 0)"
                fi
                cur=$((cur + 1))
                printf '%s\n' "$cur" > "$counter_file"
                printf '%s' "$cur"
            } 9>"${counter_file}.lock"
        )
        width="${#total}"
        printf '%s[%*s/%s]%s %s%-8s%s %s\n' "$C_DIM" "$width" "$n" "$total" "$C_RESET" "$C_BOLD" "$label" "$C_RESET" "$target"
        ;;
    msg)
        label="$2"
        target="$3"
        printf '%s[%s]%s %s\n' "$C_BOLD" "$label" "$C_RESET" "$target"
        ;;
    run)
        label="$2"
        target="$3"
        shift 3
        printf '%s[%s]%s %s\n' "$C_BOLD" "$label" "$C_RESET" "$target"
        log="$(mktemp)"
        trap 'rm -f "$log"' EXIT
        if ! "$@" >"$log" 2>&1; then
            rc=$?
            cat "$log" >&2
            exit "$rc"
        fi
        ;;
    *)
        echo "Usage: $0 <count|msg> ..." >&2
        exit 1
        ;;
esac
