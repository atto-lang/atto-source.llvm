#!/usr/bin/env python3
"""Compile linked HTTP actors and exercise their frozen native inventory ABI."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True)
parser.add_argument("--clang", required=True)
parser.add_argument("--cxx", required=True)
parser.add_argument("--root", required=True, type=Path)
args = parser.parse_args()
root = args.root.resolve()

with tempfile.TemporaryDirectory(prefix="ores-http-descriptor-") as directory:
    work = Path(directory)
    serial = (root / "examples/native-http/serial_timer_worker.atto").read_text()
    unary = (root / "examples/native-http/unary_worker.atto").read_text()
    (work / "service.atto").write_text(
        "define pub module service as\n"
        + serial.replace("actor HttpWorker", "actor Timer", 1)
        + "\n" + unary.replace("actor HttpWorker", "actor Unary", 1) + "\nend\n")
    worker = work / "worker.atto"
    worker.write_text('''import module service from "./service.atto";
define actor HttpWorker receives String as
  susp receive(ActorMail<String> mail): void {
    val request = http.claim(mail.value);
    val body = await request.body_text();
    await request.respond(200, "text/plain", body);
  }
end
''')
    env = dict(os.environ, ORESLANG_LLVMC=str(Path(args.compiler).resolve()),
               CLANG=args.clang, CXX=args.cxx, ORESLANG_HTTP_WORKER_SOURCE=str(worker),
               SANITIZE="0")
    subprocess.run(["bash", str(root / "scripts/build-native-http.sh"), str(work)],
                   env=env, check=True, timeout=90)
    harness = work / "descriptor.cpp"
    harness.write_text(r'''
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include <array>
#include <cassert>
#include <cstring>
#include <string_view>
int main() {
    // Root actor and two independently compiled imported actors.
    assert(oreslang_source_http_actor_count() == 3);
    const std::array<std::string_view, 3> names{"HttpWorker", "service.Timer", "service.Unary"};
    for (uint64_t index = 0; index < names.size(); ++index) {
        OresSourceHttpActorDescriptorV1 descriptor{};
        assert(oreslang_source_http_actor_descriptor(index, sizeof descriptor, &descriptor) == 1);
        assert(descriptor.abi_version == 1 && descriptor.struct_size == sizeof descriptor);
        assert(std::string_view(descriptor.name_utf8, descriptor.name_bytes) == names[index]);
        assert(descriptor.init && descriptor.receive_string);
        assert(descriptor.execution_domain == ORES_SOURCE_HTTP_SHARED);
        assert(descriptor.receive_mode == (index == 1 ? ORES_SOURCE_HTTP_SERIAL : ORES_SOURCE_HTTP_REENTRANT));
        assert(descriptor.unary == (index == 2 ? ORES_SOURCE_HTTP_UNARY : ORES_SOURCE_HTTP_ORDINARY));
        assert(descriptor.terminal == 0);
        assert(descriptor.heap_slots == (index == 1 ? 3 : 0));
        assert(bool(descriptor.resume_string) == (index == 1));
    }
    OresSourceHttpActorDescriptorV1 sentinel;
    std::memset(&sentinel, 0xa5, sizeof sentinel);
    std::array<unsigned char, sizeof sentinel> before;
    std::memcpy(before.data(), &sentinel, sizeof sentinel);
    assert(!oreslang_source_http_actor_descriptor(3, sizeof sentinel, &sentinel));
    assert(!oreslang_source_http_actor_descriptor(0, sizeof sentinel - 1, &sentinel));
    assert(!oreslang_source_http_actor_descriptor(0, sizeof sentinel + 1, &sentinel));
    assert(!oreslang_source_http_actor_descriptor(0, sizeof sentinel, nullptr));
    assert(std::memcmp(before.data(), &sentinel, sizeof sentinel) == 0);
    return 0;
}
''')
    objects = sorted(str(path) for path in work.glob("*.o"))
    executable = work / "descriptor-test"
    subprocess.run([args.cxx, "-std=c++17", "-O2", "-pthread",
                    "-I", str(root / "src/main/cpp"), str(harness),
                    str(root / "src/main/cpp/oreslang/runtime/NativeHttpActorTurn.cpp"),
                    str(root / "src/main/cpp/oreslang/runtime/NativeHttpClientV1.cpp"),
                    str(root / "src/main/cpp/oreslang/runtime/NativeHttpProxyV1.cpp"),
                    *objects, "-o", str(executable)], check=True, timeout=90)
    subprocess.run([str(executable)], check=True, timeout=10)

print("PASS compiled HTTP actor descriptor inventory, qualified identities, modes and checked output boundary")
