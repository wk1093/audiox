#!/bin/bash
set -euo pipefail
destination=$1
mkdir -p "$(dirname "$destination")"
pending=$(mktemp "${destination}.XXXXXX")
trap 'rm -f "$pending"' EXIT
curl -fsSL --retry 3 \
    https://raw.githubusercontent.com/schellingb/TinySoundFont/a3621a19c6504885cd9583e6e26c35bc954fc8ec/tsf.h \
    -o "$pending"
echo "70d55963c98f60ebb81518eaa1f25d46888d5180eb5f5289fd6b74ffc177d197  $pending" | sha256sum -c -
mv "$pending" "$destination"
