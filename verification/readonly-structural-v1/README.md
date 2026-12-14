# Readonly structural projection reference V1

Current-main extraction for the semantic port of #498. This is a standalone C++ reference primitive and test; it does not change compiler admission or emitted ABI. The historical branch remains untouched.

A nonempty unique field-only shape (up to 16 requirements) accepts only an authoritative named, live, synchronous source without exclusive loan. For this bounded reference, the source field metadata is unique and limited to 64 entries. Required declaration-public fields must match exact i64/boolean type, remain unmoved, and have canonical boolean bits. Extra fields are ignored, including unsupported or private fields. Projection is in shape order, independent of source layout. Rejecting any field returns an empty result. No pointer reinterpretation.

Caller obligations: trustworthy field metadata and valid C++ array/string_view lifetimes, owner loan retained through lexical argument evaluation, safe physical field loads only after admission. The reference operates on scalar snapshots; it is not a compiler verifier or a runtime memory safety boundary. The new 64-entry bound is a reference bound, not an approved language restriction.

Local GCC -Wall -Wextra -Werror -O2 and Clang ASan/UBSan each executed 5760 bounded comparisons and eight boundary/order checks; all five weakened reference predicates detected (14,7,7,7,3 divergences). Exact source blob IDs 0bc4f8050977d3b1f03f86710c2809cec048e949 and 13306ccafa217f986e3d0280f519c7ade7057359. No actual Atto guest execution.

Live main differs substantially from the migrated PR-reported base. Preserve current callable selector, foreign ABI, specialization, isolate and actor restrictions. Do not activate legacy structural lowering without a semantic port and executed compiler proof.

The independent lexical loan model enumerates 37449 histories of length 0–5 over two owners. It compares an incremental state machine to a pairwise ordering predicate and detects all four weakened models (2432,1150,1150,6348 divergences). Exact Git blob bcf8aad322f9c67e0faedc58417690fdd9b5b8bb. This abstracts one synchronous call and does not establish actual compiler loan enforcement, exceptional cleanup or nested-call refinement.
