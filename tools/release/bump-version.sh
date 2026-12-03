#!/usr/bin/env bash
set -euo pipefail

bump="${1:-}"
makefile="${2:-Makefile}"

case "$bump" in
    major|minor|patch) ;;
    *)
        echo "Usage: $0 <major|minor|patch> [Makefile]" >&2
        exit 1
        ;;
esac

read_var() {
    local name="$1"
    sed -nE "s/^${name}[[:space:]]*\?=[[:space:]]*([^[:space:]#]*).*/\1/p" "$makefile" | head -n 1
}

major="$(read_var AUDIOX_VERSION_MAJOR)"
minor="$(read_var AUDIOX_VERSION_MINOR)"
patch="$(read_var AUDIOX_VERSION_PATCH)"

if [[ ! "$major" =~ ^[0-9]+$ || ! "$minor" =~ ^[0-9]+$ || ! "$patch" =~ ^[0-9]+$ ]]; then
    echo "Could not parse numeric AUDIOX_VERSION_{MAJOR,MINOR,PATCH} from $makefile" >&2
    exit 1
fi

case "$bump" in
    major)
        major=$((major + 1))
        minor=0
        patch=0
        ;;
    minor)
        minor=$((minor + 1))
        patch=0
        ;;
    patch)
        patch=$((patch + 1))
        ;;
esac

tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

awk -v major="$major" -v minor="$minor" -v patch="$patch" '
    /^AUDIOX_VERSION_MAJOR[[:space:]]*\?=/ { print "AUDIOX_VERSION_MAJOR ?= " major; next }
    /^AUDIOX_VERSION_MINOR[[:space:]]*\?=/ { print "AUDIOX_VERSION_MINOR ?= " minor; next }
    /^AUDIOX_VERSION_PATCH[[:space:]]*\?=/ { print "AUDIOX_VERSION_PATCH ?= " patch; next }
    /^AUDIOX_VERSION_PRERELEASE[[:space:]]*\?=/ { print "AUDIOX_VERSION_PRERELEASE ?="; next }
    { print }
' "$makefile" > "$tmp"

mv "$tmp" "$makefile"
printf '%s.%s.%s\n' "$major" "$minor" "$patch"
