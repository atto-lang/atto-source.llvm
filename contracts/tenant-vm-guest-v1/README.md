# What describes a tenant-VM guest, version 1

`tools/tenant-vm/lower-guest` writes `manifest.json` beside every guest library it builds. Every host, in every language, reads
it to find the library and the SHA-256 that the library must have.

If the guest's actors take typed messages, `actors.json` is there too. It says which types each actor takes and answers, so that a
host can write a message and read the reply.

`main.tsp` and `authored.schema.json` both define the two files. Both are written by hand, neither comes from the other, and they
have to agree. `instances` holds files that both must accept or refuse.

Beyond the shape, a host that loads a guest for a tenant must:

- load the library only through the core, with the `sha256` of a manifest it has a reason to trust. The manifest is not signed,
  so whoever can change it can also change the library.
- refuse a guest whose `mode` is not `bounds`, or whose `test_defines` is not empty. Those are for tests.

## Typed messages

A message or reply is the MessagePack frame `[2, schema, digest, value]`, always in its shortest form. `digest` is the SHA-256 of
`oreslang.actor.shape.v2/` and the `shape` in `actors.json`. The guest refuses every other byte sequence, so what a host writes
wrongly is a `GuestError` and never reaches the actor.

- If `init` is not null, its frame has to be the first message. The reply is empty.
- The single byte nil (`c0`) is no message. It makes an actor start, if it has no `init` and nothing to do yet.
- A host must not use an `actors.json` whose `library_sha256` is not that of the manifest.
- As JSON a value looks the same from every host. `TenantVmTypes.hpp` has the rules, and the C API does the work.
- The text comes from the tenant's module. `lower-guest` checks its form, but a type's name can be anything printable.

To check the contract, and the files of a build:

```sh
check.sh TJSV [LOWERED_FOLDER]
```

TJSV is the validator of `ORESoftware/typespec-json-schema-validator`. CMake runs this as `tenant_vm_guest_manifest_contract`
when it finds `tjsv`.
