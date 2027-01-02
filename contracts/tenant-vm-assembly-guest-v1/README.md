# What describes an AttoAssembly tenant guest, version 1

EXPERIMENTAL. `tools/tenant-vm/lower-assembly` writes `manifest.json` beside every guest library it builds from AttoAssembly
programs. A host reads `library` and `sha256` as it does for other guests.

`main.tsp` and `authored.schema.json` both define the file. Both are written by hand, neither comes from the other, and they have to
agree. `instances` holds files that both must accept or refuse. To check them, and the files of a build:

```sh
check.sh TJSV [FOLDER]
```

`artifact_key` is for information. The rules for artifact keys say that a host works out the key from the programs, and never takes
it from a library or from this file.
