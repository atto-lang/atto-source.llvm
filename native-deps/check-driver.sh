#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
hash=$(printf '%064d' 0)
"${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -I"$here/../src/main/cpp" "$here/driver-test.cpp" -o "$tmp/driver"
driver=${ATTO_LLVM_DRIVER:-$tmp/driver}
compile() {
    "$driver" --native-dep-v1 regular archive "$1" "$hash" "$tmp/main.atto"
}
deny() {
    if compile "$1" > "$tmp/rejected.ll" 2>/dev/null; then exit 1; fi
    test ! -s "$tmp/rejected.ll"
}
for symbol in unsafe try_publish; do
    sed "s/roundtrip_blocking/$symbol/" "$here/archive.atto" > "$tmp/main.atto"
    deny "$symbol"
done
for args in '1, 2, 3' '1__0, 1' '-9223372036854775809, 0' '42, true'; do
    sed "s/4096, 3/$args/" "$here/archive.atto" > "$tmp/main.atto"
    deny roundtrip_blocking
done
echo '// oreslang:checked-i64' > "$tmp/main.atto"
cat "$here/archive.atto" >> "$tmp/main.atto"
deny roundtrip_blocking
echo '// mention oreslang:checked-i64' > "$tmp/main.atto"
sed 's/4096, 3/4_096, -3/' "$here/archive.atto" >> "$tmp/main.atto"
compile roundtrip_blocking > "$tmp/main.ll"
grep -q 'i64 4096, i64 -3)' "$tmp/main.ll"
bytes_source() {
    printf 'import db from "native:archive"; pub fnc main(%s): int { return db.sum(%s); }\n' "$1" "$2" > "$tmp/main.atto"
}
for parameter in 'bytes payload' 'Bytes db' 'Bytes payload, Bytes other' 'Bytespayload' 'int payload' ''; do
    bytes_source "$parameter" payload
    deny sum
done
for argument in '' 'other' 'payload, payload' '1, 2' 'payload.length'; do
    bytes_source 'Bytes payload' "$argument"
    deny sum
done
bytes_source 'Bytes data' data
compile sum > "$tmp/main.ll"
grep -q 'call i32 @atto_native_launch_bytes(i32 %argc, ptr %argv, ptr @pkg, ptr @symbol, ptr @digest)' "$tmp/main.ll"
cat > "$tmp/probe.c" <<'C'
int atto_native_launch_bytes(int,char**,const char*,const char*,const char*);
int main(int argc,char **argv) {
    return atto_native_launch_bytes(argc,argv,"archive","sum","approved");
}
C
"${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$here/launch.c" "$tmp/probe.c" -o "$tmp/probe"
cat > "$tmp/manager" <<'END'
#!/bin/sh
set -eu
test "$#" = 12
test "$1 $2 $3 $4 $5 $6 $7 $8 $9" = '/manifest --profile regular --allow-native archive approved --host /helper /store'
test "${10} ${11}" = 'call-bytes sum'
printf '%s\n' "${12}"
exec /bin/cat
END
chmod 700 "$tmp/manager"
probe() {
    "$tmp/probe" regular archive sum approved "$tmp/manager" /manifest /helper /store "$@"
}
for n in '' '00' '01' '-1' '+1' ' 1' '1 ' '16777217' '999999999999999999999'; do
    rc=0
    probe "$n" </dev/null > "$tmp/out" || rc=$?
    test "$rc" = 1 && test ! -s "$tmp/out"
done
test "$(probe 0 </dev/null)" = 0
test "$(probe 16777216 </dev/null)" = 16777216
printf '\000\377\101' > "$tmp/input"
{ printf '3\n'; cat "$tmp/input"; } > "$tmp/expected"
probe 3 < "$tmp/input" > "$tmp/out"
cmp "$tmp/expected" "$tmp/out"
