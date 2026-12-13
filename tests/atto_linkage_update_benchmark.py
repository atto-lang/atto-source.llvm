#!/usr/bin/env python3
"""Restricted real-compiler fixture: provider-only update latency, not a production build benchmark."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile
import time


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--clang", type=Path, required=True)
    parser.add_argument('--consumers', type=int, default=8, choices=(1, 8, 32, 128))
    parser.add_argument('--jobs', type=int, default=1, choices=(1, 2, 4, 8))
    parser.add_argument('--rounds', type=int, default=7, choices=(3, 5, 7))
    args = parser.parse_args()
    compiler = str(args.compiler.resolve(strict=True))
    clang = str(args.clang.resolve(strict=True))
    require(platform.system() == "Linux" and platform.machine() == "x86_64", "Linux x86-64 fixture only")
    env = dict(os.environ, LC_ALL="C")
    for key in ("LD_PRELOAD", "LD_LIBRARY_PATH", "LD_AUDIT"):
        env.pop(key, None)
    samples = []
    consumers = args.consumers
    with tempfile.TemporaryDirectory(prefix="atto-link-update-") as directory:
        root = Path(directory)
        def run(*argv, expected=0, output=None):
            start = time.perf_counter_ns()
            p = subprocess.run(argv, cwd=root, env=env, capture_output=True, timeout=120)
            elapsed = (time.perf_counter_ns()-start)/1e6
            require(p.returncode == expected, f"command {argv} exit {p.returncode}: {p.stderr.decode(errors='replace')}")
            if output is not None:
                (root/output).write_bytes(p.stdout)
            return elapsed, p.stdout, p.stderr

        (root/"lib").mkdir()
        (root/"api.h").write_text("#include <stdint.h>\nint64_t atto_add_i64(int64_t,int64_t);\n")
        (root/"adapter.c").write_text('#include "api.h"\nextern int64_t atto_provider_sum(int64_t,int64_t);\nint64_t atto_add_i64(int64_t a,int64_t b){return atto_provider_sum(a,b);}\n')
        (root/"exports.map").write_text("{ global: atto_add_i64; local: *; };\n")
        run(clang,"-std=c11","-O2","-fPIC","-Wall","-Wextra","-Werror","-c","adapter.c","-o","adapter.o")
        adapter_before = {p:digest(root/p) for p in ("api.h","adapter.c","adapter.o","exports.map")}

        def provider(revision):
            # No application main: a pub function is the only compilation root.
            (root/"provider.atto").write_text(f"pub fnc atto_provider_sum(int a, int b): int {{ return a + b + {revision}; }}\n")
            ms, ir, _ = run(compiler,"--target=host","provider.atto",output="provider.ll")
            require(re.search(rb"^define (?:dso_local )?i64 @atto_provider_sum\(i64 [^,]*, i64 [^)]*\)",ir,re.M),"provider ABI mismatch")
            require(not re.search(rb"^define .*@(?:main|__oreslang_guest_main)\(",ir,re.M),"unexpected main in library")
            object_ms, _, _ = run(clang,"-O2","-Wno-override-module","-fPIC","-x","ir","-c","provider.ll","-o","provider.o")
            return ms,object_ms

        def archive():
            (root/"lib/provider.next.a").unlink(missing_ok=True)
            ms,_,_=run("ar","rcs","lib/provider.next.a","adapter.o","provider.o")
            (root/"lib/provider.next.a").replace(root/"lib/provider.a")
            return ms

        def shared():
            ms,_,_=run(clang,"-shared","-Wl,-z,defs,-z,now","-Wl,--version-script=exports.map","-Wl,-soname,libprovider.so.1","provider.o","adapter.o","-o","lib/provider.next.so")
            _,exports,_=run("nm","-D","--defined-only","--format=posix","lib/provider.next.so")
            require(len(exports.splitlines())==1 and exports.startswith(b"atto_add_i64 T "),"unexpected exported symbol")
            (root/"lib/provider.next.so").replace(root/"lib/libprovider.so.1")
            return ms

        def link_static():
            def link(i):
                run(clang,f"consumer{i}.o","lib/provider.a","-o",f"static{i}")
            start=time.perf_counter_ns()
            if args.jobs==1:
                for i in range(consumers):
                    link(i)
            else:
                with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                    list(pool.map(link,range(consumers)))
            return (time.perf_counter_ns()-start)/1e6

        def verify(mode,revision):
            for i in range(consumers):
                _,out,err=run(f"./{mode}{i}",expected=30+i+revision)
                require(not out and not err,"unexpected guest output")

        provider(0)
        archive();shared()
        for i in range(consumers):
            source=f"extern fnc atto_add_i64(int a, int b): int using ffi;\npub fnc main(): int using ffi {{ return atto_add_i64({10+i},20); }}\n"
            (root/f"consumer{i}.atto").write_text(source)
            _,ir,_=run(compiler,"--target=host","--ffi-grant=atto.math.i64.v1",f"consumer{i}.atto",output=f"consumer{i}.ll")
            require(b"declare i64 @atto_add_i64(i64, i64)" in ir and b"call i64 @atto_add_i64" in ir,"consumer ABI mismatch")
            run(clang,"-O2","-Wno-override-module","-x","ir","-c",f"consumer{i}.ll","-o",f"consumer{i}.o")
            run(clang,f"consumer{i}.o","lib/libprovider.so.1","-Wl,-rpath,$ORIGIN/lib","-Wl,-z,now","-o",f"shared{i}")
            _,d,_=run("readelf","-d",f"shared{i}")
            require(b"Shared library: [libprovider.so.1]" in d,"not dynamically linked to provider")
        link_static()
        for i in range(consumers):
            _,d,_=run("readelf","-d",f"static{i}")
            require(b"Shared library: [libprovider.so.1]" not in d,"static provider not static")
        verify("static",0);verify("shared",0)
        stable = {p:digest(root/p) for i in range(consumers) for p in (f"consumer{i}.atto",f"consumer{i}.ll",f"consumer{i}.o",f"shared{i}")}
        previous=0
        for trial in range(args.rounds+1):
            revision=1-previous
            old_provider=digest(root/"lib/libprovider.so.1")
            front_ms,obj_ms=provider(revision)
            # Alternate the two packaging/linking branches to reduce order bias.
            if trial%2==0:
                shared_ms=shared()
                verify("shared",revision)
                verify("static",previous)
                archive_ms=archive();relink_ms=link_static()
            else:
                verify("static",previous)
                archive_ms=archive();relink_ms=link_static()
                shared_ms=shared()
                verify("shared",revision)
            verify("static",revision)
            require(digest(root/"lib/libprovider.so.1")!=old_provider,"provider bytes unchanged")
            require(all(digest(root/p)==v for p,v in stable.items()),"consumer artifact changed")
            require(all(digest(root/p)==v for p,v in adapter_before.items()),"adapter/header changed")
            common=front_ms+obj_ms
            sample={"trial":trial,"provider_compile_ms":front_ms,"provider_object_ms":obj_ms,"shared_link_ms":shared_ms,"static_archive_ms":archive_ms,"static_consumer_relink_ms":relink_ms,"dynamic_update_ms":common+shared_ms,"static_update_ms":common+archive_ms+relink_ms}
            print(json.dumps(sample,sort_keys=True),flush=True)
            if trial!=0: samples.append(sample)  # first update is warm-up, excluded from summary
            previous=revision
        medians={k:round(statistics.median(s[k] for s in samples),3) for k in samples[0] if k!="trial"}
        ranges={k:[round(min(s[k] for s in samples),3),round(max(s[k] for s in samples),3)] for k in ("dynamic_update_ms","static_update_ms")}
        print("RESTRICTED_UPDATE_BENCHMARK_PASS "+json.dumps({"compiler_sha256":digest(compiler),"consumers":consumers,"jobs":args.jobs,"visible_cpu_count":len(os.sched_getaffinity(0)),"measured_rounds":len(samples),"warmup_rounds":1,"static_consumer_relinks":consumers*len(samples),"dynamic_consumer_relinks":0,"stable_consumer_artifacts":len(stable),"medians_ms":medians,"ranges_ms":ranges},sort_keys=True),flush=True)


if __name__ == "__main__":
    main()
