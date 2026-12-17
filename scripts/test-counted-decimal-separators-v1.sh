#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
# This is the production counted-ready source compiler API, not the full CLI.
cat > "$work/driver.cpp" <<'CPP'
#include "oreslang/backend/CountedReadyGuest.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
int main(int argc,char** argv){
 if(argc!=2)return 3;
 std::ifstream f(argv[1]);if(!f)return 3;
 std::string s((std::istreambuf_iterator<char>(f)),{});
 try {auto out=oreslang::counted_ready::compile(s);std::cout<<out;return 0;}
 catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 2;}
}
CPP
clang++ -std=c++17 -O2 -I src/main/cpp "$work/driver.cpp" -o "$work/attoc"
python3 - "$work" <<'PY'
import json, pathlib, sys
root=pathlib.Path(sys.argv[1])
cases=json.loads(pathlib.Path('tests/fixtures/counted-decimal-separators-v1.json').read_text())['cases']
for c in cases:
 (root/(c['id']+'.atto')).write_text(c['source'])
 (root/(c['id']+'.expected')).write_text(str(c.get('expected',c.get('diagnostic'))))
 (root/(c['id']+'.mode')).write_text(c['mode'])
PY
for src in "$work"/*.atto; do
 id="$(basename "$src" .atto)"
 if [ "$(cat "$work/$id.mode")" = run ]; then
  "$work/attoc" "$src" > "$work/guest.cpp"
  clang++ -std=c++17 -O1 -pthread -I src/main/cpp -S -emit-llvm "$work/guest.cpp" -o "$work/guest.ll"
  clang++ -O1 -pthread "$work/guest.ll" -o "$work/guest"
  test "$(timeout 30 "$work/guest")" = "$(cat "$work/$id.expected")"
  clang++ -std=c++17 -O1 -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -I src/main/cpp "$work/guest.cpp" -o "$work/sanitized"
  test "$(ASAN_OPTIONS=detect_leaks=1 timeout 30 "$work/sanitized")" = "$(cat "$work/$id.expected")"
 else
  if "$work/attoc" "$src" > "$work/out" 2> "$work/err"; then exit 1; fi
  test ! -s "$work/out"
  grep -Fi "$(cat "$work/$id.expected")" "$work/err"
 fi
 echo "COUNTED_DECIMAL_PASS $id"
done
