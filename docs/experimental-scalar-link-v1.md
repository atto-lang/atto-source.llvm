# Separate compilation with one scalar export

The normal LLVM compiler has an experimental local build command. It accepts
one public pure function with no arguments and an int result in one named
module. The caller imports one namespace and returns a scalar expression
from main. No C adapter or selftest build flag is needed.

Run this example in a fresh directory on Linux x86-64 with the compiler on PATH.

```bash
set -eu
cc=oreslang-llvmc
hash() { sha256sum "$1" | cut -d' ' -f1; }
echo 'define module prices as pub fnc quote(): int { return 40; } end' > prices.atto
echo 'import namespace prices from "prices"; pub fnc main(): int { return prices.quote() + 2; }' > app.atto
link() { "$cc" --experimental-scalar-link-v1 "$1" shop shop/prices@one prices "${@:2}"; }
pin=$(hash prices.atto)
link header "$pin" prices.atto > prices.oresi
link provider "$pin" prices.atto > prices.ll
clang-19 -fPIC -shared -Wl,-z,defs,-soname,libprices.so.1 prices.ll -o libprices.so.1
rm prices.atto prices.ll
link consumer "$(hash app.atto)" app.atto "$(hash prices.oresi)" prices.oresi > app.ll
clang-19 app.ll ./libprices.so.1 '-Wl,-rpath,$ORIGIN' -Wl,-z,now -o app
rc=0
./app || rc=$?
test "$rc" = 42
```

The arguments after the mode are link domain, package release, module,
source SHA-256 and source path. Consumer mode adds interface SHA-256 and
interface path. Use a trusted build manifest for pins in real builds.
Computing them from local files here demonstrates consistency only.

The header is the existing binary ORESI v1 format. Domain, module, function,
compiler profile, ownership policy and physical signature determine the
stable symbol. Release labels come from the caller and are excluded from
the symbol so compatible releases can replace the library on the next launch.
The loader cannot authenticate a library or verify its implementation.
Only load trusted artifacts. This profile excludes borrowed values, heap
objects, effectful exports, multiple modules and live in-process unloading.

Run the full replacement and rejection test with
`bash tests/scalar-link-v1.sh /path/to/oreslang-llvmc /usr/bin/clang-19 /path/to/oreslang-no-gc-ir-audit`.

## Updating one provider

Run these commands from the repository root with paths to the updated
provider IR and existing consumer object. Use a private output directory
with a single writer. The example assumes that the executable already
depends on libprices.so.1 and searches its own directory.

```bash
bash scripts/link-scalar-provider-v1.sh /usr/bin/clang-19 shared prices.ll app.o libprices.so.1
bash scripts/link-scalar-provider-v1.sh /usr/bin/clang-19 static prices.ll app.o libprices.a
clang-19 app.o ./libprices.a -o static.next && mv -T static.next static
```

Compare the newly generated header against the trusted previous header
before reusing app.o. Recompile the consumer if its source, resolved
interface, domain, target, compiler or build policy changed. A body-only
change can reuse app.o. Restart the dynamic consumer after replacing its
library. Static consumers need a relink using the new archive.

The helper requires compiler-checked IR, builds a fresh archive or shared
object and matches the sole exported slot against the caller before rename.
A failure leaves the previous output in place. Each rename publishes one
file independently. Use a staged release directory for multi-file updates.
This does not protect against forged symbols or untrusted build inputs.

## Reusing the consumer object

For a local build with a trusted installation, create a dedicated mode 0700
directory and use the following from the repository root. The build system
must supply the pinned compiler, Clang and auditor paths, the SHA-256 of
the installation closure (including sysroot, configuration and environment),
and approved source and header digests.

```bash
set -eu
mkdir -p -m700 .scalar-cache
bash scripts/build-scalar-consumer-v1.sh "$cc" "$clang" "$audit" .scalar-cache \
  "$installation_sha" shop shop/prices@one prices "$app_sha" app.atto \
  "$interface_sha" prices.oresi > app.next.o
mv -T app.next.o app.o
```

The single entry binds the tool paths and contents, flags, installation,
domain, release, module and input hashes. A compatible provider rebuild
under the same release and header can reuse it. A new explicit release pin
conservatively causes a miss. Changing compiler semantics or the cache
protocol requires updating the tool or bumping the script's key version.
The script locks the directory and copies the selected object to stdout
before releasing it. Use a different temporary output per concurrent caller.
If either cached file is incomplete or corrupt, the next build recompiles.
The receipt detects accidental corruption. Anyone who can rewrite both
files could forge it. Never share this directory with untrusted writers.
