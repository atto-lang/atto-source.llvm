#!/usr/bin/env bash
# Compares the two definitions of what lower-assembly writes, and checks the files in FOLDER/*/*/ against both.
# usage: check.sh TJSV [FOLDER]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tjsv=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -R "$here/instances" "$work/instances"
if [ $# -gt 1 ]; then
    count=0
    for manifest in "$2"/*/*/manifest.json; do
        [ -f "$manifest" ] || { echo "no manifests in $2"; exit 1; }
        count=$((count + 1))
        cp "$manifest" "$work/instances/AssemblyGuestManifest/valid/built-$count.json"
    done
    echo "$count built manifests"
fi
cd "$work" # the validator writes its own files where it runs
"$tjsv" check --typespec="$here/main.tsp" --schema="$here/authored.schema.json" --instances="$work/instances" --report="$work/report.json"
