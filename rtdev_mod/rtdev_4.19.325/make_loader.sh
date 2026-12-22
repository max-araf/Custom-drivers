#!/bin/sh
# Regenerate the self-extracting loader with a freshly built .ko.
# usage: ./make_loader.sh [path/to/qspd_core.ko]
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
KO=${1:-$HERE/qspd_core.ko}
TPL=$HERE/loader_template.sh
OUT=$HERE/darknight_rtdev_4.19.325.sh

[ -s "$KO" ] || { echo "missing $KO" >&2; exit 1; }

LINE=$(awk '$0 == "__PAYLOAD_BELOW__" { print NR; exit }' "$TPL")
[ -n "$LINE" ] || { echo "template has no marker" >&2; exit 1; }

head -n "$LINE" "$TPL" > "$OUT"
base64 "$KO" >> "$OUT"
chmod 755 "$OUT"

echo "$OUT  ($(wc -c < "$OUT") bytes, payload $(wc -c < "$KO") bytes)"
