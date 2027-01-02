#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
flags="-Wall -Wextra -Werror -O2 -fsanitize=undefined -fno-sanitize-recover=all"
g++ -std=c++17 $flags experiments/rir1.cpp -o "$d/emit"
for row in a00 w11 x23x z12 s40; do
  if printf 'RIR1\n%s\n' "$row" | "$d/emit" > "$d/bad"; then exit 1; fi
  test ! -s "$d/bad"
done
printf 'RIR1\na01\ns20\nx32\nw03\n' | "$d/emit" > "$d/step.c"
gcc -std=c11 $flags -c "$d/step.c" -o "$d/step.o"
g++ -std=c++17 $flags -Isrc/main/cpp tests/rir1.cpp "$d/step.o" -o "$d/test"
"$d/test"

# Any incomplete, excessive or unreadable suffix must reject before output.
reject_program() {
  status=0
  "$d/emit" > "$d/bad" || status=$?
  test "$status" -eq 1
  test ! -s "$d/bad"
}
printf 'RIR1\n' | reject_program
printf 'RIR1\na01\nx31' | reject_program
printf 'RIR1\na01\n\000' | reject_program
printf 'RIR1\na01\nx31\r\n' | reject_program
awk 'BEGIN{print "RIR1";for(i=0;i<256;i++)print "s12"}' > "$d/cap"
"$d/emit" < "$d/cap" > "$d/max.c"
test "$(grep -cF 'r[1]-=r[2];' "$d/max.c")" -eq 256
test "$(grep -cF 'r[1]+=r[2];' "$d/max.c")" -eq 256
printf 's12\n' >> "$d/cap"
reject_program < "$d/cap"

# Keep the writer open across exec. The emitter must see EAGAIN, never EOF.
gcc -std=c11 $flags -x c -o "$d/pipe" - <<'C'
#include <unistd.h>
#include <fcntl.h>
int main(int argc, char **argv) {
    int p[2];
    if (argc!=2 || pipe(p) || fcntl(p[0],F_SETFL,O_NONBLOCK)<0 ||
        write(p[1],"RIR1\na01\n",9)!=9 || dup2(p[0],STDIN_FILENO)<0) return 2;
    execl(argv[1],argv[1],(char *)0);
    return 2;
}
C
status=0
"$d/pipe" "$d/emit" > "$d/bad" || status=$?
test "$status" -eq 1
test ! -s "$d/bad"
