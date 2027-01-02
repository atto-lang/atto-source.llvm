# Native import path policy

`src/main/cpp/oreslang/imports/` holds the import path rules of the Java project
resolver (`OresProjectConfig`) as a C++17 library. The compiler does not call it
yet: `ModuleLoader.cpp` links modules but accepts only `./` and `../` paths.

- `ImportPathPolicy.hpp` classifies a path (`+src/x` or the older `+/src/x`, `pkg:alias/`, relative, bare,
  absolute, `java:`), rejects control bytes and `..` escapes, and builds the
  ordered search roots.
- `ManifestSourceResolver.hpp` finds the nearest package manifest, reads it, and
  resolves a path to one physical source file.

Rules it shares with Java:

- `.atto.pkg.toml` is the package manifest, and project-root imports need it.
  `.oreslangc.cfg.toml` is the older project file.
- An import without an extension prefers `.atto` over `.ores`. An `.atto` entry
  that is not a regular file is an error and never falls back to `.ores`.
- `+` and `pkg:` imports may not leave their package or enter a nested one.
- `.java`, `java:` and other foreign sources are refused.

Limits:

- The manifest reader accepts a subset of TOML 1.0. Multiline values, dotted or
  quoted keys and literal strings are refused.
- Containment is checked on canonical paths, not on open descriptors, so a source
  tree that changes during resolution is not protected.
- A matching installed package name is not proof of lockfile provenance.

Tests: `native_import_path_policy_host_only` and `native_manifest_resolver_host_only`.
