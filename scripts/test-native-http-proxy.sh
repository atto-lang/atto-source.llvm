#!/usr/bin/env bash
# Link the compiled tests/fixtures/http_proxy_data_path_v1.atto with the native
# HTTP runtime and check the proxy rules on the wire. Either compiler can make
# the object. SANITIZE=1 is passed on to the build.
set -euo pipefail
if [[ $# != 2 ]]; then printf 'usage: %s GUEST_OBJECT OUTPUT_DIRECTORY\n' "$0" >&2; exit 2; fi
root="$(cd "$(dirname "$0")/.." && pwd)"
bash "$root/scripts/build-native-source-http.sh" "$1" "$2" >&2
"${CXX:-clang++}" -std=c++17 -O1 -pthread "$root/tests/native_http_proxy_wire_test.cpp" -o "$2/wire-test"
for carriers in 1 4; do "$2/wire-test" "$2/native-http-server" "$carriers"; done
# The memory of a request starts out undefined. glibc fills it with junk here.
MALLOC_PERTURB_=165 "$2/wire-test" "$2/native-http-server" 4
