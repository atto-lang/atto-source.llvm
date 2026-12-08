#!/usr/bin/env bash
set -euo pipefail
compiler=$1
clang=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
run_case() {
  printf '%s\n' "$1" > "$tmp/case.atto"
  "$compiler" "$tmp/case.atto" > "$tmp/case.ll"
  for opt in O0 O2; do
    "$clang" "-$opt" -Wno-override-module -x ir "$tmp/case.ll" -o "$tmp/guest"
    set +e
    "$tmp/guest"
    rc=$?
    set -e
    if test "$rc" != 42; then
      printf 'guest %s returned %s, expected 42: %s\n' "$opt" "$rc" "$1" >&2
      exit 1
    fi
  done
}
reject() {
  printf '%s\n' "pub fnc main(): int { $1 return 0; }" > "$tmp/reject.atto"
  if "$compiler" "$tmp/reject.atto" > "$tmp/reject.ll" 2> "$tmp/reject.err"; then
    echo "invalid aggregate accepted" >&2
    exit 1
  fi
  test ! -s "$tmp/reject.ll"
  if ! grep -Fq -- "$2" "$tmp/reject.err"; then
    printf 'expected diagnostic %s for %s\n' "$2" "$1" >&2
    cat "$tmp/reject.err" >&2
    exit 1
  fi
}
run_case 'pub fnc main(): int { const Record<infer R> r=(a=1,b=true); const Tuple<infer T> t=(true,2); const struct<infer S> s={a:3}; const Record<R> r2=(b=false,a=10); const Tuple<T> t2=(false,12); const struct<S> s2={a:20}; return r2.a+t2[1]+s2.a; }'
run_case 'pub fnc main(): int { const Record r=(a=10); const Tuple t=(true,12); const struct s={a:20}; return r.a+t[1]+s.a; }'
run_case 'pub fnc main(): int { const Record<infer R> r=(a=-1); const Record<R> s=(a=43); return r.a+s.a; }'
reject 'const Record<infer> r=(a=1);' E_TYPE_NAME
reject 'const Record<R> r=(a=1);' E_UNKNOWN_TYPE
reject 'const Record<infer Map> r=(a=1);' E_TYPE_NAME
reject 'const Record<infer R> r=(a=1); const Tuple<infer R> t=(1,2);' E_DUPLICATE_TYPE
reject 'const Record<infer R> r=(a=1); const Record<R> s=(a=true);' E_TYPE_MISMATCH
reject 'const Record<infer R> r=(a=1); const Record<R> s=(a=1,b=2);' E_TYPE_MISMATCH
reject 'const Record<infer R> r=(a=1,b=2); const Record<R> s=(a=1);' E_TYPE_MISMATCH
reject 'const Record<infer R> r=(a=1,a=2);' E_DUPLICATE_FIELD
reject 'const Tuple<infer T> t=(1,true); const Tuple<T> s=(true,1);' E_TYPE_MISMATCH
reject 'const Tuple<infer T> t=(1,true); const Tuple<T> s=(1,);' E_TYPE_MISMATCH
reject 'const struct<infer S> s={a:1}; const Record<S> r=(a=1);' E_AGGREGATE_KIND
reject 'const Record<infer R> r=(a=unknown);' E_TYPE_INFER_AMBIGUOUS
run_case 'pub fnc main(): int { const t=(); return 42; }'
run_case 'pub fnc main(): int { const t=(/* empty */); const Record r=(); const Record s={}; const Tuple u=(); return 42; }'
run_case 'pub fnc main(): int { const Record<infer R> r=(); const Record<R> s={}; return 42; }'
run_case 'pub fnc main(): int { const Tuple<infer T> t=(); const Tuple<T> u=(); return 42; }'
run_case 'pub fnc main(): int { const Tuple t=(42,); return t[0]; }'
run_case 'pub fnc main(): int { const Record r={a:40,b=2}; return r.a+r.b; }'
run_case 'pub fnc main(): int { const Tuple t=(42); return t[0]; }'
run_case 'pub fnc main(): int { const Tuple<infer T> t=(1); const Tuple<T> u=(42,); return u[0]; }'
reject 'const Tuple<infer T> t=(1,2); const Tuple<T> u=(42);' E_TYPE_MISMATCH
reject 'const Record<infer R> r=(); const Tuple<R> t=();' E_AGGREGATE_KIND
reject 'const Tuple<infer T> t=(); const Record<T> r=();' E_AGGREGATE_KIND
reject 'const Record<infer R> r={a:1}; const Record<R> s=();' E_TYPE_MISMATCH
reject 'const Record<infer R> r=(); const Record<R> s={a:1};' E_TYPE_MISMATCH
reject 'const Tuple<infer T> t=(1,2); const Tuple<T> u=();' E_TYPE_MISMATCH
reject 'const struct s={};' E_EMPTY_AGGREGATE
reject 'const t=(); const t=();' 'duplicate aggregate local'
run_case 'pub fnc main(): int { const x=(42); return x; }'
reject 'const Tuple t=(x:42);' E_TYPE_INFER_AMBIGUOUS
reject 'const Record r=(42);' E_TYPE_NAME
run_case 'pub fnc main(): int { const t=(|20,22|); return t[0]+t[1]; }'
run_case 'pub fnc main(): int { const t=(|42|); return t[0]; }'
run_case 'pub fnc main(): int { const u=(); const v=(.); const t=(||); const r={||}; return 42; }'
run_case 'pub fnc main(): int { const r={|foo=40,bar:2|}; return r.foo+r.bar; }'
run_case 'pub fnc main(): int { const r={|"foo"=42|}; return r.foo; }'
run_case 'pub fnc main(): int { const r=("foo"=42); return r.foo; }'
run_case 'pub fnc main(): int { const r=(foo=42); return r.foo; }'
run_case 'pub fnc main(): int { const Record<infer R> r={||}; const Record<R> s={}; return 42; }'
run_case 'pub fnc main(): int { const Tuple t=[20,22]; return t[0]+t[1]; }'
run_case 'pub fnc main(): int { const Tuple t=|20,22|; return t[0]+t[1]; }'
run_case 'pub fnc main(): int { const Tuple t=([20,22]); return t[0]+t[1]; }'
run_case 'pub fnc main(): int { const Tuple t=||; const Tuple s=[]; return 42; }'
reject 'const r={|foo=5,"foo"=6|};' E_DUPLICATE_FIELD
reject 'const r={|"foo-bar"=5|};' E_RECORD_LABEL
reject 'const r={|"foo":5|};' 'expected aggregate delimiter'
reject 'const r={|foo="true"|};' E_TYPE_INFER_AMBIGUOUS
reject 'const r={|foo=5,"|" };' E_RECORD_LABEL
reject 'const Tuple t={||};' E_TUPLE_CONTEXT
reject 'const Tuple t=(.);' E_TYPE_INFER_AMBIGUOUS
reject 'const Record r=(.);' E_TYPE_NAME
reject 'const r={|foo=5|);' 'expected aggregate delimiter'
reject 'const t=(|1,,2|);' E_TYPE_INFER_AMBIGUOUS
reject 'const Record<infer R> r={|a=1|}; const Record<R> s={||};' E_TYPE_MISMATCH
run_case 'pub fnc main(): int { const t=.(20,22); return t[0]+t[1]; }'
run_case 'pub fnc main(): int { const t=.(42); return t[0]; }'
run_case 'pub fnc main(): int { const t=.(); const r=.{}; const u=(.); return 42; }'
run_case 'pub fnc main(): int { const r=.{foo=40,bar:2}; return r.foo+r.bar; }'
run_case 'pub fnc main(): int { const r=.{"foo"=42}; return r.foo; }'
run_case 'pub fnc main(): int { const Record r=.{foo=42}; return r.foo; }'
run_case 'pub fnc main(): int { const Tuple t=.(42); return t[0]; }'
reject 'const Tuple t=.{};' E_AGGREGATE_KIND
reject 'const Record r=.();' E_AGGREGATE_KIND
reject 'const r=.{"foo":5};' 'expected aggregate delimiter'
reject 'const r=.{foo=5,"foo"=6};' E_DUPLICATE_FIELD
reject 'const r=.{foo=5);' 'expected aggregate delimiter'
reject 'const t=.(1,,2);' E_TYPE_INFER_AMBIGUOUS
run_case 'pub fnc main(): int { const m={}; return 42+m.size(); }'
run_case 'pub fnc main(): int { const Map m={}; return 42+m.size(); }'
run_case 'pub fnc main(): int { const Record r=(); const Record s={}; const t=.(); return 42; }'
run_case 'pub fnc main(): int { const t=.(20,.,22); return t[0]+t[2]; }'
run_case 'pub fnc main(): int { const t=(|20, ., 22|); return t[0]+t[2]; }'
run_case 'pub fnc main(): int { const Tuple<infer T> t=.(.); const Tuple<T> u=.((.)); return 42; }'
run_case 'pub fnc main(): int { const Tuple<infer T> t=.(.,.); const Tuple<T> u=(| (.), (.) |); return 42; }'
reject 'const Tuple<infer T> t=.(); const Tuple<T> u=.(.);' E_TYPE_MISMATCH
reject 'const Tuple<infer T> t=.(1); const Tuple<T> u=.(.);' E_TYPE_MISMATCH
reject 'const t=.(.,, .);' E_TYPE_INFER_AMBIGUOUS
reject 'const t=.(.foo);' E_UNIT_SLOT
reject 'const r=.{x=.};' E_TYPE_INFER_AMBIGUOUS
# Generate all 128 four-level alternating Record/Tuple delimiter combinations.
# These are actual native guest targets, not a parser-only inventory.
wrap_record() {
  case "$1" in
    0) printf '(%s=%s)' "$2" "$3" ;;
    1) printf '{%s:%s}' "$2" "$3" ;;
    2) printf '{|%s=%s|}' "$2" "$3" ;;
    3) printf '.{%s=%s}' "$2" "$3" ;;
  esac
}
wrap_tuple() {
  case "$1" in
    0) printf '(|%s|)' "$2" ;;
    1) printf '.(%s)' "$2" ;;
  esac
}
for r1 in 0 1 2 3; do
  for r2 in 0 1 2 3; do
    for t1 in 0 1; do
      for t2 in 0 1; do
        rtrt=$(wrap_record "$r1" a "$(wrap_tuple "$t1" "$(wrap_record "$r2" b "$(wrap_tuple "$t2" 42)")")")
        trtr=$(wrap_tuple "$t1" "$(wrap_record "$r1" a "$(wrap_tuple "$t2" "$(wrap_record "$r2" b 42)")")")
        run_case "pub fnc main(): int { const r=$rtrt; return r.a[0].b[0]; }"
        run_case "pub fnc main(): int { const t=$trtr; return t[0].a[0].b; }"
      done
    done
  done
done
run_case 'pub fnc main(): int { const r={|a={},b=.{},c={||},d=.(),e=.(.),f=(||),x=42|}; return r.x+r.a.size(); }'
run_case 'pub fnc main(): int { const Record<infer R> r=.{a=.{},b=.(),c=(.),d={},x=1}; const Record<R> s=(a=(),b=[],c=(),d={},x=42); return s.x+s.d.size(); }'
run_case 'pub fnc main(): int { const Tuple<infer T> t=.(.{a=.(.{b=1})}); const Tuple<T> u=(| (a=(|{b:42}|)) |); return u[0].a[0].b; }'
run_case 'pub fnc main(): int { const r=(outer={inner:(value=42)}); return r.outer.inner.value; }'
run_case 'pub fnc main(): int { const r=(|{a:.(.,{b:42})}|); return r[0].a[1].b; }'
run_case 'pub fnc main(): int { const Unit u=(); const Unit v=(.); const t=.(42,.); return t[0]; }'
reject 'const Record<infer R> r=.{a={}}; const Record<R> s=.{a=.{}};' E_TYPE_MISMATCH
reject 'const Record<infer R> r=.{a=.()}; const Record<R> s=.{a=(.)};' E_TYPE_MISMATCH
reject 'const Record<infer R> r=.{a=.{x=1}}; const Record<R> s=.{a={}};' E_TYPE_MISMATCH
reject 'const Tuple<infer T> t=.(.{a=.(.{b=1})}); const Tuple<T> u=.(.{a=.(.{b=true})});' E_TYPE_MISMATCH
reject 'const Tuple<infer T> t=.(.{a=.(.{b=1})}); const Tuple<T> u=.(.{a=.(.,.{b=1})});' E_TYPE_MISMATCH
reject 'const r=.{a=(x=1,x=2)};' E_DUPLICATE_FIELD
reject 'const r=.{a=(x:=1)};' E_TYPE_INFER_AMBIGUOUS
reject 'const r=.{a=[1,2]};' E_TYPE_INFER_AMBIGUOUS
# Owner-approved normalized Record marker. These are native execution
# targets (both O0 and O2), not proof of guest execution in the authoring host.
for expr in '(v:40,w:2)' '(:,v:40,w:2)' '(v=40,w=2)' '(:,v=40,w=2)' '(v:40,w=2)' '(:,v=40,w:2,)'; do
  run_case "pub fnc main(): int { const r=$expr; return r.v+r.w; }"
done
run_case 'pub fnc main(): int { const Record<infer R> r=(v:1,w=true); const Record<R> s=(:,w:true,v=42); return s.v; }'
run_case 'pub fnc main(): int { const r=(:,inner:(:,x:42)); return r.inner.x; }'
run_case 'pub fnc main(): int { const Record<infer R> r=(:); const Record<R> s={}; return 42; }'
run_case 'pub fnc main(): int { const Record<infer R> r=(:,nested:(:),x:1); const Record<R> s=(nested=.{},x=42); return s.x; }'
reject 'const r=(:,);' E_LITERAL_KIND
reject 'const r=(:,42);' E_TYPE_NAME
reject 'const r=(:,x:1,x=2);' E_DUPLICATE_FIELD
reject 'const r=(:,x:1,2);' E_TYPE_NAME
reject 'const r=(:, "first name"=1);' E_RECORD_LABEL
reject 'const r=(:,missing);' E_RECORD_CAPTURE
reject 'const r=(:, :missing);' E_RECORD_CAPTURE
reject 'const r=(:,x: :x);' E_TYPE_INFER_AMBIGUOUS
reject 'const Record<infer R> r=(x:1); const Record<R> s=(:,x=true);' E_TYPE_MISMATCH
reject 'const Tuple r=(:,x:1);' E_TYPE_INFER_AMBIGUOUS
# Literal constexpr lexical capture, not general evaluation/ownership.
for expr in '(:,v,w)' '(:, :v,:w)' '(:v,:w)' '(:,v:v,w=w)' '(v:v,w=w)' '{:v,:w}' '.{:v,:w}'; do
  run_case "pub fnc main(): int { const v=40; const int w=2; const r=$expr; return r.v+r.w; }"
done
run_case 'pub fnc main(): int { const v=42; const r=(:,x:v); return r.x; }'
run_case 'pub fnc main(): int { const r=(:,x:1); const v=42; const s=(:,v); return s.v; }'
run_case 'pub fnc main(): int { const bool flag=true; const int v=42; const Record<infer R> r=(:,flag,v); const Record<R> s=(v:42,flag=true); return s.v; }'
run_case 'pub fnc main(): int { const v=42; const r=(:,inner:(:,v)); return r.inner.v; }'
run_case 'pub fnc main(): int { const v=-1; const r=(:,v); return r.v+43; }'
run_case 'pub fnc main(): int { const v=42; const r=(:,v); return v; }'
run_case 'pub fnc main(): int { const v=42; return v; }'
reject 'const r=(:,v); const v=42;' E_RECORD_CAPTURE
reject 'const v=42; const r=(:,v,:v);' E_DUPLICATE_FIELD
reject 'const v=42; const r=(:,v,v:1);' E_DUPLICATE_FIELD
reject 'const v=42; const v=41; const r=(:,v);' 'duplicate aggregate local'
reject 'const v=42; const v=(:,x:1);' 'duplicate aggregate local'
reject 'const int v=true; const r=(:,v);' E_TYPE_MISMATCH
reject 'const bool v=42; const r=(:,v);' E_TYPE_MISMATCH
reject 'const v=42; const Record<infer v> r=(:,v);' E_DUPLICATE_TYPE
reject 'const Record<infer R> r=(:,x:1); const R=42; const s=(:,R);' 'duplicate aggregate local'
# Nested immutable Record capture preserves the complete value (not spread).
for expr in '{:v}' '.{:v}' '(:,v)' '{v:v}' '{v:{x:42}}'; do
  run_case "pub fnc main(): int { const v=.{x:42}; const r=$expr; return r.v.x; }"
done
run_case 'pub fnc main(): int { const v=.{x:42}; const r={v:{:v}}; return r.v.v.x; }'
run_case 'pub fnc main(): int { const v=.{x:42}; const Record<infer R> r={:v}; const Record<R> s={v:{x:42}}; return s.v.x; }'
reject 'const v=.{x:42}; const Record<infer R> r={x:42}; const Record<R> s={:v};' E_TYPE_MISMATCH
# Captured immutable Tuple, empty Map and Unit retain their own kind.
for expr in '{:v}' '(:v)' '(:,v)' '(:, :v)' '.{:v}' '{v:v}'; do
  run_case "pub fnc main(): int { const v=.(42); const r=$expr; return r.v[0]; }"
  run_case "pub fnc main(): int { const v={}; const r=$expr; return 42+r.v.size(); }"
done
run_case 'pub fnc main(): int { const Unit v=(.); const Record<infer R> r={:v}; const Record<R> s={v:(.),}; return 42; }'
run_case 'pub fnc main(): int { const v=.(42); const Record<infer R> r={:v}; const Record<R> s={v:.(42)}; return s.v[0]; }'
reject 'const struct v={x:42}; const r={:v};' E_RECORD_CAPTURE
reject 'const v=.(42); const Record<infer R> r={:v}; const Record<R> s={v:{x:42}};' E_TYPE_MISMATCH
reject 'const v={}; const Record<infer R> r={:v}; const Record<R> s={v:.{}};' E_TYPE_MISMATCH
# The repeated label is diagnosed before the missing separator. The next
# distinct-label case still requires the delimiter diagnostic.
reject 'const v=42; const r=(:v,v);' E_DUPLICATE_FIELD
reject 'const v=42; const w=1; const r=(:v,w);' 'expected aggregate delimiter'
reject 'const v=.{x:42}; const r={:v,v:{x:42}};' E_DUPLICATE_FIELD
reject 'const v=.{x:42}; const Record<infer R> r={:v}; const Record<R> s={v:{x:true}};' E_TYPE_MISMATCH
exp='const a0=.{x:42};'
for i in $(seq 1 20); do
  prev=$((i-1))
  exp+="const a$i={left:a$prev,right:a$prev};"
done
reject "$exp" E_AGGREGATE_DEPTH
reject 'const Record<infer R> R=();' 'duplicate aggregate local'
reject 'const Record<infer R> r=(); const Tuple R=();' 'duplicate aggregate local'
reject 'const Tuple t=(); const Record<infer t> r=();' E_DUPLICATE_TYPE
echo 'Named aggregate LLVM native guests: 203 x O0/O2, 79 rejection cases'

# AOT erasure qualification: compare the entire emitted guest IR against
# the scalar baseline at the same source path. This detects even unused
# aggregate heap allocations, additional calls or runtime dependencies.
# Equal IR is a relative erasure proof, not proof that the whole toolchain
# or process is GC-free.
printf '%s\n' 'pub fnc main(): int { return 42; }' > "$tmp/case.atto"
"$compiler" "$tmp/case.atto" > "$tmp/scalar-baseline.ll"
for expr in '{:v}' '(:v)' '(:,v)' '(:, :v)' '.{:v}' '{v:v}'; do
  run_case "pub fnc main(): int { const v=.{x:42}; const r=$expr; const s=(:,r); return s.r.v.x; }"
  cmp "$tmp/scalar-baseline.ll" "$tmp/case.ll"
done
echo 'AOT constexpr capture IR identity: six source forms, O0/O2 guest targets'

# Explicit brace-colon Record: actual O0/O2 native guest targets.
# The scalar-profile identifier key restriction is unchanged.
for expr in '{:,v,w}' '{:,:v,:w}' '{:,v,:w,}' '{:,v:v,w=w}' '{:,v,w:2}'; do
  run_case "pub fnc main(): int { const v=40; const int w=2; const r=$expr; return r.v+r.w; }"
done
run_case 'pub fnc main(): int { const r={:}; const m={}; return 42+m.size(); }'
run_case 'pub fnc main(): int { const Record<infer R> r={:}; const Record<R> s={}; return 42; }'
run_case 'pub fnc main(): int { const Record<infer R> r={:,nested:{:},x:1}; const Record<R> s={nested:{},x:42}; return s.x; }'
run_case 'pub fnc main(): int { const v=42; const r={:,inner:{:,v}}; return r.inner.v; }'
run_case 'pub fnc main(): int { const v=-7; const r={:,v}; return r.v+49; }'
reject 'const r={:,};' E_LITERAL_KIND
reject 'const r={:,42};' E_TYPE_NAME
reject 'const r={:,missing};' E_RECORD_CAPTURE
reject 'const v=42; const r={:,v,:v};' E_DUPLICATE_FIELD
reject 'const v=42; const w=2; const r={:v,w};' 'expected aggregate delimiter'
reject 'const v=42; const r=.{:,v};' E_RECORD_CAPTURE
reject 'const r={:,x=>42};' 'expected aggregate delimiter'
reject 'const Record<infer R> r={:,empty:{:}}; const Record<R> s={empty:.(.)};' E_TYPE_MISMATCH
# Same source path and exact whole emitted IR as a scalar-only guest.
for expr in '{:,v}' '{:,:v}' '{:,v:v}'; do
  run_case "pub fnc main(): int { const v=.{x:42}; const r=$expr; const s={:,r}; return s.r.v.x; }"
  cmp "$tmp/scalar-baseline.ll" "$tmp/case.ll"
done
echo 'Brace-colon Record: 13 native O0/O2 guest targets, 8 rejection targets, 3 IR comparisons'
