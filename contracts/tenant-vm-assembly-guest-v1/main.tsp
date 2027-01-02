import "@typespec/json-schema";
using TypeSpec.JsonSchema;

/** EXPERIMENTAL. What tools/tenant-vm/lower-assembly writes beside a guest library, as manifest.json. README.md says how to use it. */
namespace Atto.TenantVm;

@id("Sha256")
@pattern("^[0-9a-f]{64}$")
scalar Sha256 extends string;

@id("AssemblyBackend")
enum AssemblyBackend {
  cranelift,
  llvm,
}

@id("AssemblyProgram")
model AssemblyProgram {
  /** Name of the source file, without its folder. */
  @pattern("^[^/]+$")
  input: string;

  /** Of the program's bytes in binary form. */
  sha256: Sha256;
}

@id("AssemblyGuestManifest")
model AssemblyGuestManifest {
  schema: "atto-tenant-vm-assembly-guest-v1";

  /** AttoAssembly is not an approved format for untrusted code. */
  experimental: true;

  /** In the same folder. */
  library: "guest.so" | "guest.dylib";

  /** Of the library. A host loads exactly these bytes or nothing. */
  sha256: Sha256;

  backend: AssemblyBackend;

  /** The key that the library carries, which names the programs, the compiler and the processor it was built for. */
  artifact_key: Sha256;

  /** In the order of their actor kinds, from 0. */
  @minItems(1)
  @maxItems(64)
  programs: AssemblyProgram[];

  /** First line of its version. */
  clang: string;
}
