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
cases=json.loads(pathlib.Path('tests/fixtures/counted-dynamic-overflow-v1.json').read_text())['cases']
for c in cases:
 (root/(c['id']+'.atto')).write_text(c['source'])
 (root/(c['id']+'.expected')).write_text(str(c.get('expected','E_I64_OVERFLOW')))
 (root/(c['id']+'.mode')).write_text(c['mode'])
PY
for src in "$work"/*.atto; do
 id="$(basename "$src" .atto)"
 "$work/attoc" "$src" > "$work/guest.cpp"
 clang++ -std=c++17 -O1 -pthread -I src/main/cpp -S -emit-llvm "$work/guest.cpp" -o "$work/guest.ll"
 clang++ -O1 -pthread "$work/guest.ll" -o "$work/guest"
 clang++ -std=c++17 -O1 -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -I src/main/cpp "$work/guest.cpp" -o "$work/sanitized"
 for exe in guest sanitized; do
  rc=0
  ASAN_OPTIONS=detect_leaks=1 timeout 30 "$work/$exe" > "$work/out" 2> "$work/err" || rc=$?
  if [ "$(cat "$work/$id.mode")" = run ]; then
   test "$rc" = 0
   test "$(cat "$work/out")" = "$(cat "$work/$id.expected")"
   test ! -s "$work/err"
  else
   test "$rc" = 2
   test ! -s "$work/out"
   if [ "$(cat "$work/$id.mode")" = invalid-count ]; then
    test "$(cat "$work/err")" = SelectCountInvalid
   else
    test "$(cat "$work/err")" = E_I64_OVERFLOW
   fi
  fi
 done
 echo "COUNTED_DYNAMIC_OVERFLOW_PASS $id"
done
