#!/usr/bin/env python3
"""Every libc function the native C runtime imports is in RuntimeLibcNames.hpp."""
import pathlib
import re
import subprocess
import sys
import tempfile

clang, root = sys.argv[1], pathlib.Path(sys.argv[2])
source = root / "src/main/cpp/oreslang"
header = (source / "backend/RuntimeLibcNames.hpp").read_text()
families = tuple(re.findall(r'"([^"]+)"', re.search(r"family : \{(.*?)\}", header, re.S)[1]))
listed = set(re.findall(r'"([^"]+)"', re.search(r"names = \{(.*?)\};", header, re.S)[1]))

mac = sys.platform == "darwin"
imported, defined, compiled = {}, set(), 0
with tempfile.TemporaryDirectory() as directory:
    for unit in sorted((source / "runtime").glob("*.c")):
        output = pathlib.Path(directory) / (unit.name + ".o")
        # A source for another platform does not compile here and is not linked here.
        if subprocess.run([clang, "-std=c11", "-I", str(root / "src/main/cpp"), "-c", str(unit),
                           "-o", str(output)], capture_output=True).returncode:
            continue
        compiled += 1
        for line in subprocess.run(["nm", str(output)], capture_output=True, text=True,
                                   check=True).stdout.splitlines():
            kind, name = line.split()[-2:]
            if mac:
                name = name[1:]
            name = name.split("$")[0].split("@")[0]
            if kind == "U":
                imported.setdefault(name, unit.name)
            else:
                defined.add(name)

assert compiled >= 30, f"only {compiled} runtime sources compiled"
assert "read" in imported, "the runtime no longer reads through libc; check this test"
missing = {name: unit for name, unit in imported.items()
           if name not in defined and not name.startswith("_") and name not in listed
           and not name.startswith(families)
           and not re.match(r"(ores|atto)", name) and name not in ("stdout", "stderr", "stdin", "environ")}
assert not missing, f"add to RuntimeLibcNames.hpp: {missing}"
print(f"RUNTIME_LIBC_NAMES_PASS sources={compiled} names={len(imported)}")
