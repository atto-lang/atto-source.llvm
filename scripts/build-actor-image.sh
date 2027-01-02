#!/usr/bin/env bash
# Link a compiled guest object as an actor image that a running program, built
# with ATTO_ACTOR_UPGRADE=1, can load. Runtime calls are bound when it is loaded.
set -euo pipefail
if [[ $# != 2 ]]; then printf 'usage: %s GUEST_OBJECT OUTPUT_IMAGE\n' "$0" >&2; exit 2; fi
tables="$(nm -g "$1" | awk '$2 != "U" && $3 ~ /^_?(oreslang_source_mail_actor_(count|table)|atto_source_mail_contract_table)_v1$/ {count++} END {print count+0}')"
http="$(nm -g "$1" | awk '$2 != "U" && $3 ~ /^_?(oreslang_source_http_actor_(count|descriptor)|atto_source_http_state_table_v1)$/ {count++} END {print count+0}')"
[[ "$tables" == 3 || "$http" == 3 ]] || { printf 'the guest object has no general or HTTP actors to load\n' >&2; exit 2; }
if [[ "$(uname -s)" == Darwin ]]; then
    "${CLANG:-clang}" -bundle -undefined dynamic_lookup "$1" -o "$2"
else
    # Without -Bsymbolic the image's own calls would reach the program's code.
    "${CLANG:-clang}" -shared -Wl,-Bsymbolic -Wl,-z,now "$1" -o "$2"
fi
