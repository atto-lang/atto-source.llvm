#!/usr/bin/env bash
# Exercise the actual generated private ring helpers, not general source syntax.
set -euo pipefail
compiler="${1:?compiler path required}"
cxx="${2:-clang++}"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
printf '%s\n' 'pub suspends fnc main(): int using io, suspend { return 42; }' > "$work/guest.atto"
"$compiler" --local-scalar-channel-v1 "$work/guest.atto" > "$work/guest.cpp"
cat > "$work/probe.cpp" <<'CPP'
#define main emitted_guest_main
#include "guest.cpp"
#undef main
#include <cassert>
#include <limits>
template<std::size_t N> bool same(const Ring<N>& a,const Ring<N>& b){
  if(a.head!=b.head||a.tail!=b.tail||a.count!=b.count||a.closed!=b.closed)return false;
  for(std::size_t i=0;i<N;++i)if(a.values[i]!=b.values[i])return false;
  return true;
}
template<std::size_t N> void exercise(){
  Ring<N> c{};auto before=c;
  assert(try_read(c).status==ReadStatus::empty&&same(c,before));
  for(std::size_t i=0;i<N;++i)assert(try_send(c,static_cast<I>(i))==WriteStatus::ok);
  before=c;assert(try_send(c,-1)==WriteStatus::full&&same(c,before));
  auto first=try_read(c);assert(first.status==ReadStatus::some&&first.value==0);
  assert(try_send(c,std::numeric_limits<I>::min())==WriteStatus::ok);
  c.closed=true;before=c;
  assert(try_send(c,std::numeric_limits<I>::max())==WriteStatus::closed&&same(c,before));
  for(std::size_t i=1;i<N;++i){auto r=try_read(c);assert(r.status==ReadStatus::some&&r.value==static_cast<I>(i));}
  auto last=try_read(c);assert(last.status==ReadStatus::some&&last.value==std::numeric_limits<I>::min());
  before=c;assert(try_read(c).status==ReadStatus::eof&&same(c,before));
  assert(try_read(c).status==ReadStatus::eof&&same(c,before));
  assert(try_send(c,0)==WriteStatus::closed&&same(c,before));
  Ring<N> other{};send(other,42);auto wrapped=read(other);assert(wrapped.ok&&wrapped.some&&wrapped.value==42);
  other.closed=true;wrapped=read(other);assert(wrapped.ok&&!wrapped.some);
  if constexpr(N<16)exercise<N+1>();
}
int main(){assert(emitted_guest_main()==42);exercise<1>();}
CPP
flags=(-std=c++17 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ "$(uname -s)" == Linux ]]; then flags+=(-no-pie); fi
for opt in -O0 -O2; do
  "$cxx" "${flags[@]}" "$opt" "$work/probe.cpp" -o "$work/probe"
  "$work/probe"
  echo "LOCAL_SCALAR_CHANNEL_TYPED_ATTEMPTS_PASS $opt capacities=16 INTERNAL_RUNTIME_ONLY"
done
