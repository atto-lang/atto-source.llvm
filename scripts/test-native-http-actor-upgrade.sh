#!/usr/bin/env bash
# Hot upgrade of a live HTTP actor. The three objects are
# tests/fixtures/http_actor_upgrade_v1.atto as it is, with v1 replaced by v2,
# and with the state field `count` renamed. Each may come from either compiler.
set -euo pipefail
if [[ $# != 4 ]]; then printf 'usage: %s OLD_OBJECT NEW_OBJECT OTHER_STATE_OBJECT OUTPUT_DIRECTORY\n' "$0" >&2; exit 2; fi
root="$(cd "$(dirname "$0")/.." && pwd)"
ATTO_ACTOR_UPGRADE=1 bash "$root/scripts/build-native-source-http.sh" "$1" "$4" >&2
bash "$root/scripts/build-actor-image.sh" "$2" "$4/new.image"
bash "$root/scripts/build-actor-image.sh" "$3" "$4/other.image"
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
"${CXX:-clang++}" -std=c++17 -O1 -Wall -Wextra -Wpedantic -Werror -pthread "$root/tests/native_http_actor_upgrade_test.cpp" -o "$4/upgrade-test"
"$4/upgrade-test" "$4/native-http-server" "$4/new.image" "$(sha "$4/new.image")" "$4/other.image" "$(sha "$4/other.image")"
