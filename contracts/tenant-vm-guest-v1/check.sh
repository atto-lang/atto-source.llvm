#!/usr/bin/env bash
# Compares the two definitions of what lower-guest writes, and checks the files in LOWERED_FOLDER/*/ against both.
# usage: check.sh TJSV [LOWERED_FOLDER]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
tjsv=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -R "$here/instances" "$work/instances"
if [ $# -gt 1 ]; then
    count=0 typed=0
    for manifest in "$2"/*/manifest.json; do
        [ -f "$manifest" ] || { echo "no manifests in $2"; exit 1; }
        cp "$manifest" "$work/instances/GuestManifest/valid/built-$(basename "$(dirname "$manifest")").json"
        count=$((count + 1))
        actors=$(dirname "$manifest")/actors.json
        if [ -f "$actors" ]; then
            cp "$actors" "$work/instances/TypedActors/valid/built-$(basename "$(dirname "$manifest")").json"
            typed=$((typed + 1))
        fi
    done
    echo "$count built manifests, $typed of them with typed actors"
fi
cd "$work" # the validator writes its own files where it runs
"$tjsv" check --typespec="$here/main.tsp" --schema="$here/authored.schema.json" --instances="$work/instances" --report="$work/report.json"
